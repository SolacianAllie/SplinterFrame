// SPDX-License-Identifier: GPL-3.0-or-later
//
// Side-camera SteamVR overlay viewer.
// Maps /dev/shm/frame-sidecam filled by libsidecam-hook.so inside XRService
// and presents a head-locked wide night-vision overlay.
#include <openvr.h>
#include <vulkan/vulkan.h>

#include "sidecam_shm.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define VK(x)                                                                                                          \
    do {                                                                                                               \
        VkResult r_ = (x);                                                                                             \
        if (r_ != VK_SUCCESS) {                                                                                        \
            fprintf(stderr, "%s failed: %d\n", #x, int(r_));                                                           \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

std::vector<std::string> split(const std::string &s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

// Two device-local RGBA images with host-visible staging buffers.
struct VkUploader {
    VkInstance instance{};
    VkPhysicalDevice pdev{};
    VkDevice dev{};
    VkQueue queue{};
    uint32_t family = 0;
    VkCommandPool pool{};
    struct Slot {
        VkImage image{};
        VkDeviceMemory image_mem{};
        VkBuffer staging{};
        VkDeviceMemory staging_mem{};
        void *mapped = nullptr;
        VkCommandBuffer cmd{};
        VkFence fence{};
        bool initialized = false;
    } slots[2];
    int next = 0;
    uint32_t w = 0, h = 0;

    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties p;
        vkGetPhysicalDeviceMemoryProperties(pdev, &p);
        for (uint32_t i = 0; i < p.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
        fprintf(stderr, "no memory type\n");
        exit(1);
    }

    void init(uint32_t width, uint32_t height) {
        w = width;
        h = height;
        char buf[4096] = {};
        vr::VRCompositor()->GetVulkanInstanceExtensionsRequired(buf, sizeof(buf));
        auto iext_s = split(buf);
        std::vector<const char *> iext;
        for (auto &s : iext_s) iext.push_back(s.c_str());
        fprintf(stderr, "vulkan instance extensions: %s\n", buf);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "frame-sidecam-viewer";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = uint32_t(iext.size());
        ici.ppEnabledExtensionNames = iext.data();
        VK(vkCreateInstance(&ici, nullptr, &instance));

        uint64_t out = 0;
        vr::VRSystem()->GetOutputDevice(&out, vr::TextureType_Vulkan, instance);
        pdev = reinterpret_cast<VkPhysicalDevice>(out);
        if (!pdev) {
            uint32_t n = 1;
            vkEnumeratePhysicalDevices(instance, &n, &pdev);
        }
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pdev, &props);
        fprintf(stderr, "vulkan device: %s\n", props.deviceName);

        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pdev, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qf(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(pdev, &nq, qf.data());
        for (uint32_t i = 0; i < nq; i++)
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                family = i;
                break;
            }

        memset(buf, 0, sizeof(buf));
        vr::VRCompositor()->GetVulkanDeviceExtensionsRequired(pdev, buf, sizeof(buf));
        auto dext_s = split(buf);
        std::vector<const char *> dext;
        for (auto &s : dext_s) dext.push_back(s.c_str());
        fprintf(stderr, "vulkan device extensions: %s\n", buf);
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(dext.size());
        dci.ppEnabledExtensionNames = dext.data();
        VK(vkCreateDevice(pdev, &dci, nullptr, &dev));
        vkGetDeviceQueue(dev, family, 0, &queue);

        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        VK(vkCreateCommandPool(dev, &pci, nullptr, &pool));

        for (auto &s : slots) {
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = VK_FORMAT_R8G8B8A8_UNORM;
            ii.extent = {w, h, 1};
            ii.mipLevels = 1;
            ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK(vkCreateImage(dev, &ii, nullptr, &s.image));
            VkMemoryRequirements mr;
            vkGetImageMemoryRequirements(dev, s.image, &mr);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK(vkAllocateMemory(dev, &ai, nullptr, &s.image_mem));
            VK(vkBindImageMemory(dev, s.image, s.image_mem, 0));

            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = VkDeviceSize(w) * h * 4;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            VK(vkCreateBuffer(dev, &bi, nullptr, &s.staging));
            vkGetBufferMemoryRequirements(dev, s.staging, &mr);
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex =
                mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VK(vkAllocateMemory(dev, &ai, nullptr, &s.staging_mem));
            VK(vkBindBufferMemory(dev, s.staging, s.staging_mem, 0));
            VK(vkMapMemory(dev, s.staging_mem, 0, bi.size, 0, &s.mapped));

            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            VK(vkAllocateCommandBuffers(dev, &cai, &s.cmd));
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            VK(vkCreateFence(dev, &fci, nullptr, &s.fence));
        }
    }

    static void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                        VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
    }

    vr::EVROverlayError present(vr::VROverlayHandle_t overlay, const uint8_t *pixels) {
        Slot &s = slots[next];
        next ^= 1;
        VK(vkWaitForFences(dev, 1, &s.fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(dev, 1, &s.fence));
        memcpy(s.mapped, pixels, size_t(w) * h * 4);

        VkCommandBufferBeginInfo bb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(s.cmd, &bb));
        barrier(s.cmd, s.image, s.initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(s.cmd, s.staging, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(s.cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VK(vkEndCommandBuffer(s.cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s.cmd;
        VK(vkQueueSubmit(queue, 1, &si, s.fence));
        VK(vkWaitForFences(dev, 1, &s.fence, VK_TRUE, UINT64_MAX));
        s.initialized = true;

        vr::VRVulkanTextureData_t data{};
        data.m_nImage = uint64_t(s.image);
        data.m_pDevice = dev;
        data.m_pPhysicalDevice = pdev;
        data.m_pInstance = instance;
        data.m_pQueue = queue;
        data.m_nQueueFamilyIndex = family;
        data.m_nWidth = w;
        data.m_nHeight = h;
        data.m_nFormat = VK_FORMAT_R8G8B8A8_UNORM;
        data.m_nSampleCount = 1;
        vr::Texture_t tex{&data, vr::TextureType_Vulkan, vr::ColorSpace_Auto};
        return vr::VROverlay()->SetOverlayTexture(overlay, &tex);
    }
};

constexpr uint32_t TEX_W = 1280;
constexpr uint32_t TEX_H = 1557;
constexpr uint32_t LEGACY_TEX_H = 480;
constexpr uint32_t OLD_NORM_TEX_H = 1920;
constexpr int POS_Y_MAX = 500;
constexpr int POS_Y_PHYS_MIN = 100;
constexpr int POS_Y_PHYS_MAX = 400;
constexpr int POS_EDGE_PHYS_MIN = 150;
constexpr int POS_Y_CENTER = 250;
constexpr int POS_FORMAT_VERSION = 3;
constexpr double VIEW_PIXEL_M = 0.001875; // 2.4m reference width / 1280
constexpr double VIEW_VERTICAL_CENTER_M = -0.2854;
constexpr double VIEW_TOP_M = VIEW_VERTICAL_CENTER_M + double(TEX_H) * 0.5 * VIEW_PIXEL_M;

struct GainState {
    double gain = 1.0;
    bool have = false;
    int last_p99 = 0;
};

// Normalize every displayed frame immediately from its 99th percentile. LED
// PWM can change the brightness of successive long-exposure frames by several
// times; a smoothed gain lags behind and turns that into visible flicker.
// Anchor the top percentile high (235) so bright surfaces and light flares
// stay near white like headset passthrough instead of being compressed down.
double compute_gain(const uint8_t *frame, GainState &st) {
    uint32_t hist[256] = {};
    uint64_t n = 0;
    for (uint32_t y = 0; y < SIDECAM_HEIGHT; y += 2) {
        const uint8_t *row = frame + y * SIDECAM_STRIDE;
        for (uint32_t x = 0; x < SIDECAM_WIDTH; x += 2) {
            hist[row[x]]++;
            n++;
        }
    }
    uint64_t acc = 0;
    int p99 = 1;
    for (int i = 0; i < 256; i++) {
        acc += hist[i];
        if (acc >= (n * 99) / 100) {
            p99 = i;
            break;
        }
    }
    st.last_p99 = p99;
    double want = 235.0 / double(std::max(p99, 1));
    want = std::max(0.25, std::min(16.0, want));
    st.gain = want;
    st.have = true;
    return st.gain;
}

double sampled_mean(const uint8_t *frame) {
    uint64_t sum = 0;
    uint64_t n = 0;
    for (uint32_t y = 0; y < SIDECAM_HEIGHT; y += 4) {
        const uint8_t *row = frame + y * SIDECAM_STRIDE;
        for (uint32_t x = 0; x < SIDECAM_WIDTH; x += 4) {
            sum += row[x];
            n++;
        }
    }
    return double(sum) / double(n);
}

// The upper tracking cameras alternate long/short exposure frames. Track the
// mean brightness of each sequence parity and display only the brighter (long
// exposure) half. This does not depend on an absolute darkness threshold, so
// it keeps working in brightly lit rooms and under LED flicker.
struct ExposureSelector {
    double mean_ema[2] = {0.0, 0.0};
    int samples[2] = {0, 0};
    int chosen_parity = -1;
    uint64_t skipped = 0;

    bool accept(uint64_t frame_count, const uint8_t *frame) {
        int p = int(frame_count & 1u);
        double m = sampled_mean(frame);
        if (samples[p] == 0) mean_ema[p] = m;
        else mean_ema[p] = mean_ema[p] * 0.85 + m * 0.15;
        samples[p]++;
        if (samples[0] >= 4 && samples[1] >= 4) {
            if (chosen_parity < 0) {
                chosen_parity = (mean_ema[1] >= mean_ema[0]) ? 1 : 0;
            } else {
                int other = 1 - chosen_parity;
                if (mean_ema[other] > mean_ema[chosen_parity] * 1.15) chosen_parity = other;
            }
        }
        if (chosen_parity < 0 || p != chosen_parity) {
            skipped++;
            return false;
        }
        return true;
    }
};

// Convert the headset passthrough tint hue to an RGB multiplier. SteamVR's
// monochrome passthrough tint behaves like a bright HSV hue at moderate
// saturation; using the same hue keeps side previews color-matched.
void hue_tint_rgb(double hue, double &r, double &g, double &b) {
    hue -= std::floor(hue);
    constexpr double sat = 0.60;
    double h6 = hue * 6.0;
    int sector = int(std::floor(h6)) % 6;
    if (sector < 0) sector += 6;
    double c = sat;
    double x = c * (1.0 - std::fabs(std::fmod(h6, 2.0) - 1.0));
    double m = 1.0 - c;
    double cr = 0.0, cg = 0.0, cb = 0.0;
    switch (sector) {
    case 0: cr = c; cg = x; break;
    case 1: cr = x; cg = c; break;
    case 2: cg = c; cb = x; break;
    case 3: cg = x; cb = c; break;
    case 4: cr = x; cb = c; break;
    default: cr = c; cb = x; break;
    }
    r = cr + m;
    g = cg + m;
    b = cb + m;
}

bool read_tint_hue(const std::string &path, double &hue) {
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::string text;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        text.append(buf, size_t(n));
        if (text.size() > 1024 * 1024) break;
    }
    close(fd);
    size_t cam = text.find("\"camera\"");
    if (cam == std::string::npos) return false;
    size_t key = text.find("\"monochromeTintHue\"", cam);
    if (key == std::string::npos) return false;
    size_t colon = text.find(':', key);
    if (colon == std::string::npos) return false;
    const char *start = text.c_str() + colon + 1;
    char *end = nullptr;
    double v = std::strtod(start, &end);
    if (end == start || !std::isfinite(v)) return false;
    hue = v - std::floor(v);
    return true;
}

std::string default_vrsettings_path() {
    const char *home = getenv("HOME");
    if (home && *home) return std::string(home) + "/.config/openvr/config/steamvr.vrsettings";
    return "/home/steamos/.config/openvr/config/steamvr.vrsettings";
}

constexpr int SIDE_LUT_RAW_SCALE = 16; // 1/16 raw-LSB precision between sensor counts
constexpr int SIDE_LUT_SIZE = 256 * SIDE_LUT_RAW_SCALE;

void make_rgba_lut(double gain, double hue, uint8_t lut[SIDE_LUT_SIZE][4]) {
    double tr = 1.0, tg = 1.0, tb = 1.0;
    hue_tint_rgb(hue, tr, tg, tb);
    for (int i = 0; i < SIDE_LUT_SIZE; i++) {
        double raw = double(i) / double(SIDE_LUT_RAW_SCALE);
        double u = std::min(255.0, raw * gain) / 255.0;
        // Keep the original contrast so dark areas stay dark; the higher
        // exposure anchor above keeps bright areas/flares near white.
        double v = std::pow(u, 0.60) * 255.0;
        lut[i][0] = uint8_t(std::max(0, std::min(255, int(std::lround(v * tr)))));
        lut[i][1] = uint8_t(std::max(0, std::min(255, int(std::lround(v * tg)))));
        lut[i][2] = uint8_t(std::max(0, std::min(255, int(std::lround(v * tb)))));
        lut[i][3] = 255;
    }
}

struct PeripheralPositions {
    int left_x = 210;
    int left_y = POS_Y_CENTER;
    int right_x = 910;
    int right_y = POS_Y_CENTER;
    int scale = 100; // percent of the base 160x213 portrait preview
    bool operator==(const PeripheralPositions &o) const {
        return left_x == o.left_x && left_y == o.left_y && right_x == o.right_x && right_y == o.right_y &&
               scale == o.scale;
    }
    bool operator!=(const PeripheralPositions &o) const { return !(*this == o); }
};

static constexpr int PREVIEW_BASE_W = 160;
static constexpr int PREVIEW_BASE_H = 213;
static constexpr int PREVIEW_SCALE_MIN = 50;
static constexpr int PREVIEW_SCALE_MAX = 200;

static int clamp_int(int v, int lo, int hi) { return std::max(lo, std::min(hi, v)); }

static void preview_size(int scale, int &w, int &h) {
    scale = clamp_int(scale, PREVIEW_SCALE_MIN, PREVIEW_SCALE_MAX);
    w = (PREVIEW_BASE_W * scale + 50) / 100;
    h = (PREVIEW_BASE_H * scale + 50) / 100;
}

static void clamp_positions(PeripheralPositions &p) {
    p.scale = clamp_int(p.scale, PREVIEW_SCALE_MIN, PREVIEW_SCALE_MAX);
    int pw = 0, ph = 0;
    preview_size(p.scale, pw, ph);
    int inset_max = int(TEX_W) / 2 - pw; // touch at centre, never overlap
    int left_inset = clamp_int(p.left_x, POS_EDGE_PHYS_MIN, inset_max);
    int right_inset = clamp_int(int(TEX_W) - (p.right_x + pw), POS_EDGE_PHYS_MIN, inset_max);
    p.left_x = left_inset;
    p.right_x = int(TEX_W) - pw - right_inset;
    p.left_y = clamp_int(p.left_y, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
    p.right_y = clamp_int(p.right_y, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
}

bool read_positions_file(const std::string &path, PeripheralPositions &out) {
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[1024] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    PeripheralPositions p;
    int version = 1;
    bool have_left_y = false, have_right_y = false;
    std::istringstream in(std::string(buf, size_t(n)));
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string s) {
            size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) return std::string();
            size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        };
        std::string key = trim(line.substr(0, eq));
        std::string raw = trim(line.substr(eq + 1));
        if (raw.empty()) continue;
        try {
            int v = std::stoi(raw);
            if (key == "left_x") p.left_x = v;
            else if (key == "left_y") { p.left_y = v; have_left_y = true; }
            else if (key == "right_x") p.right_x = v;
            else if (key == "right_y") { p.right_y = v; have_right_y = true; }
            else if (key == "scale") p.scale = v;
            else if (key == "version") version = v;
        } catch (...) {
        }
    }
    if (version < POS_FORMAT_VERSION) {
        int pw = 0, ph = 0;
        preview_size(clamp_int(p.scale, PREVIEW_SCALE_MIN, PREVIEW_SCALE_MAX), pw, ph);
        double span = double(int(TEX_H) - ph);
        auto convert_old = [&](int old_y) {
            double center_m = 0.0;
            if (version < 2) {
                center_m = (double(LEGACY_TEX_H) * 0.5 - (double(old_y) + double(ph) * 0.5)) * VIEW_PIXEL_M;
            } else {
                center_m = (double(int(OLD_NORM_TEX_H) - ph) *
                            (0.5 - double(old_y) / double(POS_Y_MAX))) * VIEW_PIXEL_M;
            }
            double y = double(POS_Y_MAX) *
                       (((VIEW_TOP_M - center_m) / VIEW_PIXEL_M - double(ph) * 0.5) / span);
            return clamp_int(int(std::lround(y)), POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
        };
        if (have_left_y) p.left_y = convert_old(p.left_y);
        if (have_right_y) p.right_y = convert_old(p.right_y);
    }
    clamp_positions(p);
    out = p;
    return true;
}

void fill_test_pattern(std::vector<uint8_t> &rgba) {
    for (uint32_t y = 0; y < TEX_H; y++) {
        for (uint32_t x = 0; x < TEX_W; x++) {
            uint8_t *p = &rgba[(y * TEX_W + x) * 4];
            bool border = x < 8 || x >= TEX_W - 8 || y < 8 || y >= TEX_H - 8;
            if (border) {
                p[0] = 255; p[1] = 40; p[2] = 200; p[3] = 255;
            } else if (x < TEX_W / 2) {
                p[0] = uint8_t(x * 255 / (TEX_W / 2));
                p[1] = uint8_t(y * 255 / TEX_H);
                p[2] = 20; p[3] = 255;
            } else {
                p[0] = 20;
                p[1] = uint8_t(y * 255 / TEX_H);
                p[2] = uint8_t((x - TEX_W / 2) * 255 / (TEX_W / 2));
                p[3] = 255;
            }
        }
    }
}

// Raw upper-side camera frames are mounted sideways: the left camera's bottom
// faces the left edge and the right camera's bottom faces the right edge. Rotate
// each frame 90 degrees toward upright, producing portrait 480x640 images.
enum class CameraRotation { CCW, CW };

inline uint32_t camera_source_index(int dx, int dy, CameraRotation rot) {
    // dx/dy are coordinates in the upright rotated frame (480 wide x 640 tall).
    if (rot == CameraRotation::CCW) {
        // Left camera: rotate 90 degrees counter-clockwise.
        int sx = SIDECAM_WIDTH - 1 - dy;
        int sy = dx;
        return uint32_t(sy * SIDECAM_STRIDE + sx);
    }
    // Right camera: rotate 90 degrees clockwise.
    int sx = dy;
    int sy = SIDECAM_HEIGHT - 1 - dx;
    return uint32_t(sy * SIDECAM_STRIDE + sx);
}

// Downsampling uses an exact area average over the source footprint instead of
// point sampling.  The preview is typically ~3x smaller than the sensor image,
// so point sampling threw away 8 of every 9 pixels and turned sensor shot noise
// into sparkle.  Averaging first cuts noise ~3x and also prevents aliasing
// shimmer while the head moves.
constexpr int MAX_AXIS_SPAN = 16; // preview scale >= 50% -> at most 7 raw pixels per axis
struct AxisSpan {
    int src[MAX_AXIS_SPAN];
    float w[MAX_AXIS_SPAN];
    int count = 0;
};

struct MirrorScratch {
    int pw = 0;
    int ph = 0;
    std::vector<AxisSpan> xs, ys;
    std::vector<float> boxed, filtered;

    static void build_axis(int src_len, int dst_len, std::vector<AxisSpan> &spans) {
        spans.resize(size_t(dst_len));
        for (int d = 0; d < dst_len; d++) {
            double a = double(d) * double(src_len) / double(dst_len);
            double b = double(d + 1) * double(src_len) / double(dst_len);
            int i0 = int(std::floor(a));
            int i1 = int(std::ceil(b));
            AxisSpan &sp = spans[size_t(d)];
            sp.count = 0;
            double wsum = 0.0;
            for (int s = i0; s < i1 && sp.count < MAX_AXIS_SPAN; s++) {
                double lo = std::max(a, double(s));
                double hi = std::min(b, double(s + 1));
                if (hi <= lo) continue;
                sp.src[sp.count] = clamp_int(s, 0, src_len - 1);
                sp.w[sp.count] = float(hi - lo);
                wsum += hi - lo;
                sp.count++;
            }
            for (int i = 0; i < sp.count; i++) sp.w[i] = float(double(sp.w[i]) / wsum);
        }
    }

    void prepare(int w, int h) {
        if (w == pw && h == ph) return;
        pw = w;
        ph = h;
        build_axis(SIDECAM_HEIGHT, w, xs); // rotated width = 480
        build_axis(SIDECAM_WIDTH, h, ys);  // rotated height = 640
        size_t n = size_t(w) * size_t(h);
        boxed.resize(n);
        filtered.resize(n);
    }
};

void box_downsample_rotated(const uint8_t *src, CameraRotation rot, const MirrorScratch &sc,
                            std::vector<float> &out) {
    const int w = sc.pw;
    const int h = sc.ph;
    for (int py = 0; py < h; py++) {
        const AxisSpan &ys = sc.ys[size_t(py)];
        float *dst_row = &out[size_t(py) * size_t(w)];
        for (int px = 0; px < w; px++) {
            const AxisSpan &xs = sc.xs[size_t(px)];
            float sum = 0.0f;
            for (int j = 0; j < ys.count; j++) {
                int cy = ys.src[j];
                float wy = ys.w[j];
                for (int k = 0; k < xs.count; k++) {
                    uint32_t idx = camera_source_index(xs.src[k], cy, rot);
                    sum += wy * xs.w[k] * float(src[idx]);
                }
            }
            dst_row[px] = sum;
        }
    }
}

// Mild edge-preserving 3x3 bilateral filter on the area-averaged preview.  The
// area average has already removed most of the sensor shot noise; this pass
// only cleans the remaining grain without smearing low-contrast dark-room
// detail like a wider filter does.  The range exponent stays in raw sensor
// units so both the dim left camera and brighter right camera get the same
// edge threshold regardless of display gain.
void denoise_preview(const float *in, float *out, int w, int h) {
    constexpr int R = 1;
    static float spatial[(2 * R + 1) * (2 * R + 1)];
    static float range_lut[SIDE_LUT_SIZE];
    static bool init = false;
    if (!init) {
        constexpr double sigma_s = 1.0;
        constexpr double sigma_r = 2.0;
        for (int dy = -R; dy <= R; dy++) {
            for (int dx = -R; dx <= R; dx++) {
                spatial[(dy + R) * (2 * R + 1) + (dx + R)] =
                    float(std::exp(-double(dx * dx + dy * dy) / (2.0 * sigma_s * sigma_s)));
            }
        }
        for (int i = 0; i < SIDE_LUT_SIZE; i++) {
            double d = double(i) / double(SIDE_LUT_RAW_SCALE);
            range_lut[i] = float(std::exp(-(d * d) / (2.0 * sigma_r * sigma_r)));
        }
        init = true;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const float c = in[size_t(y) * size_t(w) + size_t(x)];
            float sum = c * spatial[R * (2 * R + 1) + R];
            float wsum = spatial[R * (2 * R + 1) + R];
            for (int dy = -R; dy <= R; dy++) {
                int yy = y + dy;
                if (yy < 0) yy = 0;
                else if (yy >= h) yy = h - 1;
                const float *row = &in[size_t(yy) * size_t(w)];
                const float *sw_row = &spatial[(dy + R) * (2 * R + 1)];
                for (int dx = -R; dx <= R; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    int xx = x + dx;
                    if (xx < 0) xx = 0;
                    else if (xx >= w) xx = w - 1;
                    float v = row[xx];
                    float d = std::fabs(v - c);
                    int ri = int(d * float(SIDE_LUT_RAW_SCALE) + 0.5f);
                    if (ri >= SIDE_LUT_SIZE) ri = SIDE_LUT_SIZE - 1;
                    float wt = sw_row[dx + R] * range_lut[ri];
                    sum += wt * v;
                    wsum += wt;
                }
            }
            out[size_t(y) * size_t(w) + size_t(x)] = sum / wsum;
        }
    }
}

void blit_preview(const float *src, const uint8_t lut[SIDE_LUT_SIZE][4], int dst_x, int dst_y, int dst_w,
                  int dst_h, std::vector<uint8_t> &rgba) {
    for (int pyi = 0; pyi < dst_h; pyi++) {
        const float *src_row = &src[size_t(pyi) * size_t(dst_w)];
        uint8_t *row = &rgba[(size_t(dst_y + pyi) * TEX_W + size_t(dst_x)) * 4];
        for (int pxi = 0; pxi < dst_w; pxi++) {
            int idx = int(src_row[pxi] * float(SIDE_LUT_RAW_SCALE) + 0.5f);
            if (idx < 0) idx = 0;
            else if (idx >= SIDE_LUT_SIZE) idx = SIDE_LUT_SIZE - 1;
            memcpy(row + size_t(pxi) * 4, lut[idx], 4);
        }
    }
}

void render_mirrors(const uint8_t *left, const uint8_t *right, const uint8_t lut_l[SIDE_LUT_SIZE][4],
                    const uint8_t lut_r[SIDE_LUT_SIZE][4], const PeripheralPositions &pos,
                    MirrorScratch &scratch, std::vector<uint8_t> &rgba) {
    memset(rgba.data(), 0, rgba.size());
    // Upright portrait mirrors, sized by the dashboard scale slider.  The
    // overlay itself is curved in SteamVR so mirror panels near the screen edge
    // wrap toward the headset and angle to face its centre.
    int pw = PREVIEW_BASE_W, ph = PREVIEW_BASE_H;
    preview_size(pos.scale, pw, ph);
    scratch.prepare(pw, ph);
    int lx = clamp_int(pos.left_x, 0, int(TEX_W) - pw);
    int rx = clamp_int(pos.right_x, 0, int(TEX_W) - pw);
    auto vertical_tex_top = [&](int v) {
        double span = double(int(TEX_H) - ph);
        int top = int(std::lround(double(v) * span / double(POS_Y_MAX)));
        return clamp_int(top, 0, int(TEX_H) - ph);
    };
    int ly = vertical_tex_top(pos.left_y);
    int ry = vertical_tex_top(pos.right_y);
    auto draw_camera = [&](const uint8_t *src, CameraRotation rot, const uint8_t lut[SIDE_LUT_SIZE][4],
                           int x0, int y0) {
        box_downsample_rotated(src, rot, scratch, scratch.boxed);
        denoise_preview(scratch.boxed.data(), scratch.filtered.data(), pw, ph);
        blit_preview(scratch.filtered.data(), lut, x0, y0, pw, ph, rgba);
    };
    draw_camera(left, CameraRotation::CCW, lut_l, lx, ly);
    draw_camera(right, CameraRotation::CW, lut_r, rx, ry);
    constexpr int WHITE_IDX = 255 * SIDE_LUT_RAW_SCALE;
    uint8_t border_r = uint8_t(lut_l[WHITE_IDX][0] * 3 / 4);
    uint8_t border_g = uint8_t(lut_l[WHITE_IDX][1] * 3 / 4);
    uint8_t border_b = uint8_t(lut_l[WHITE_IDX][2] * 3 / 4);
    auto draw_border = [&](int x0, int y0) {
        for (int pyi = 0; pyi < ph; pyi++) {
            for (int pxi = 0; pxi < pw; pxi++) {
                bool border = pxi < 2 || pxi >= pw - 2 || pyi < 2 || pyi >= ph - 2;
                if (!border) continue;
                uint8_t *dp = &rgba[(size_t(y0 + pyi) * TEX_W + x0 + pxi) * 4];
                dp[0] = border_r; dp[1] = border_g; dp[2] = border_b; dp[3] = 210;
            }
        }
    };
    draw_border(lx, ly);
    draw_border(rx, ry);
}

bool copy_slot(SidecamCamSlot *slot, uint8_t *dst, uint64_t *last_fc) {
    uint64_t fc = __atomic_load_n(&slot->frame_count, __ATOMIC_ACQUIRE);
    if (fc == *last_fc || fc == 0) return false;
    for (int attempt = 0; attempt < 100; attempt++) {
        uint32_t s1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if (s1 == 0 || (s1 & 1u)) {
            usleep(500);
            continue;
        }
        memcpy(dst, slot->data, SIDECAM_FRAME_SIZE);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            *last_fc = fc;
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char **argv) {
    double fps = 30.0;
    double distance = 1.0;
    double width_m = 2.4;
    double duration = 0.0;
    bool test_pattern = false;
    std::string position_file;
    std::string settings_file;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atof(argv[++i]);
        else if (!strcmp(argv[i], "--distance") && i + 1 < argc) distance = atof(argv[++i]);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc) width_m = atof(argv[++i]);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) duration = atof(argv[++i]);
        else if (!strcmp(argv[i], "--position-file") && i + 1 < argc) position_file = argv[++i];
        else if (!strcmp(argv[i], "--settings-file") && i + 1 < argc) settings_file = argv[++i];
        else if (!strcmp(argv[i], "--test-pattern")) test_pattern = true;
        else fprintf(stderr, "unknown argument: %s\n", argv[i]);
    }
    if (fps < 1) fps = 1;
    if (fps > 90) fps = 90;
    if (settings_file.empty()) settings_file = default_vrsettings_path();
    double tint_hue = 0.33;
    bool have_tint_hue = read_tint_hue(settings_file, tint_hue);
    fprintf(stderr, "tint hue %s from %s (%.4f)\n", have_tint_hue ? "loaded" : "fallback",
            settings_file.c_str(), tint_hue);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IOLBF, 0);

    vr::EVRInitError err = vr::VRInitError_None;
    vr::VR_Init(&err, vr::VRApplication_Overlay);
    if (err != vr::VRInitError_None) {
        fprintf(stderr, "VR_Init(Overlay) failed: %s\n", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        return 1;
    }
    vr::VROverlayHandle_t overlay = 0;
    auto oe = vr::VROverlay()->CreateOverlay("frame.sidecam.view", "Side Cameras", &overlay);
    if (oe != vr::VROverlayError_None) {
        fprintf(stderr, "CreateOverlay failed: %d %s\n", int(oe), vr::VROverlay()->GetOverlayErrorNameFromEnum(oe));
        vr::VR_Shutdown();
        return 1;
    }
    double height_m = width_m * double(TEX_H) / double(TEX_W);
    vr::VROverlay()->SetOverlayWidthInMeters(overlay, float(width_m));
    // Curve the overlay into a cylinder around the viewer so content near the
    // edges wraps toward the headset and angles to face its centre.
    constexpr double kPi = 3.14159265358979323846;
    double curve_radius = std::fabs(distance);
    if (curve_radius < 1e-3) curve_radius = 1e-3;
    float curvature = float(width_m / (2.0 * kPi * curve_radius));
    curvature = std::max(0.0f, std::min(0.999f, curvature));
    auto ce = vr::VROverlay()->SetOverlayCurvature(overlay, curvature);
    float got_curvature = 0.0f;
    vr::VROverlay()->GetOverlayCurvature(overlay, &got_curvature);
    vr::VROverlay()->SetOverlayInputMethod(overlay, vr::VROverlayInputMethod_None);
    vr::VROverlay()->SetOverlayFlag(overlay, vr::VROverlayFlags_VisibleInDashboard, true);
    vr::VROverlay()->SetOverlayFlag(overlay, vr::VROverlayFlags_NoDashboardTab, true);
    vr::VROverlay()->SetOverlaySortOrder(overlay, 1000);
    vr::HmdMatrix34_t transform{};
    transform.m[0][0] = 1.0f;
    transform.m[1][1] = 1.0f;
    transform.m[2][2] = 1.0f;
    transform.m[0][3] = 0.0f;
    transform.m[1][3] = float(VIEW_VERTICAL_CENTER_M);
    transform.m[2][3] = float(-distance);
    auto te = vr::VROverlay()->SetOverlayTransformTrackedDeviceRelative(overlay, vr::k_unTrackedDeviceIndex_Hmd,
                                                                        &transform);
    fprintf(stderr,
            "overlay created handle=%llu width=%.2fm height=%.2fm distance=%.2fm yoff=%.3fm transform_err=%d "
            "curvature=%.3f (set_err=%d got=%.3f)\n",
            (unsigned long long)overlay, width_m, height_m, distance, VIEW_VERTICAL_CENTER_M, int(te), curvature,
            int(ce), got_curvature);

    VkUploader vk;
    vk.init(TEX_W, TEX_H);
    std::vector<uint8_t> rgba(size_t(TEX_W) * TEX_H * 4, 0); // fully transparent placeholder
    if (test_pattern) fill_test_pattern(rgba);
    auto pe = vk.present(overlay, rgba.data());
    fprintf(stderr, "initial present err=%d\n", int(pe));
    vr::VROverlay()->ShowOverlay(overlay);

    SidecamShm *shm = nullptr;
    auto map_shm = [&]() -> bool {
        if (shm) return true;
        int fd = open(SIDECAM_PATH, O_RDWR | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(SidecamShm)) {
            close(fd);
            return false;
        }
        void *p = mmap(nullptr, sizeof(SidecamShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return false;
        SidecamShm *s = static_cast<SidecamShm *>(p);
        if (s->magic != SIDECAM_MAGIC || s->version != SIDECAM_VERSION) return false;
        shm = s;
        return true;
    };
    if (map_shm()) {
        shm->viewer_pid = uint32_t(getpid());
        __atomic_store_n(&shm->active, 1u, __ATOMIC_RELEASE);
        fprintf(stderr, "mapped shm hook_pid=%u\n", shm->hook_pid);
    } else {
        fprintf(stderr, "shm not ready; waiting for %s\n", SIDECAM_PATH);
    }

    std::vector<uint8_t> incoming_l(SIDECAM_FRAME_SIZE), incoming_r(SIDECAM_FRAME_SIZE);
    std::vector<uint8_t> left(SIDECAM_FRAME_SIZE), right(SIDECAM_FRAME_SIZE);
    uint64_t last_fc[2] = {0, 0};
    bool has_left = false, has_right = false;
    ExposureSelector select_l, select_r;
    GainState gain_l, gain_r;
    uint8_t lut_l[SIDE_LUT_SIZE][4], lut_r[SIDE_LUT_SIZE][4];
    for (int i = 0; i < SIDE_LUT_SIZE; i++) {
        lut_l[i][0] = lut_r[i][0] = 0;
        lut_l[i][1] = lut_r[i][1] = 0;
        lut_l[i][2] = lut_r[i][2] = 0;
        lut_l[i][3] = lut_r[i][3] = 255;
    }
    MirrorScratch render_scratch;
    bool need_upload = false;
    PeripheralPositions positions;
    auto apply_positions_file = [&]() {
        PeripheralPositions p;
        if (read_positions_file(position_file, p) && p != positions) {
            positions = p;
            need_upload = true;
            fprintf(stderr, "positions file -> left=%d,%d right=%d,%d scale=%d%%\n", positions.left_x,
                    positions.left_y, positions.right_x, positions.right_y, positions.scale);
        }
    };
    apply_positions_file();

    auto t0 = std::chrono::steady_clock::now();
    auto last_config_check = t0;
    auto last_tint_check = t0;
    auto last_status = t0;
    auto last_present = t0 - std::chrono::hours(1);
    const auto present_interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / fps));
    uint64_t uploaded = 0;
    uint64_t loopn = 0;
    while (!g_stop) {
        auto now = std::chrono::steady_clock::now();
        if (duration > 0.0 && std::chrono::duration<double>(now - t0).count() >= duration) break;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_config_check).count() > 200) {
            last_config_check = now;
            if (!position_file.empty()) apply_positions_file();
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tint_check).count() > 500) {
            last_tint_check = now;
            double h = 0.0;
            if (read_tint_hue(settings_file, h) && std::fabs(h - tint_hue) > 0.0005) {
                tint_hue = h;
                make_rgba_lut(gain_l.have ? gain_l.gain : 1.0, tint_hue, lut_l);
                make_rgba_lut(gain_r.have ? gain_r.gain : 1.0, tint_hue, lut_r);
                need_upload = true;
                fprintf(stderr, "tint hue -> %.4f\n", tint_hue);
            }
        }
        vr::VREvent_t ev;
        while (vr::VROverlay()->PollNextOverlayEvent(overlay, &ev, sizeof(ev))) {}
        while (vr::VRSystem()->PollNextEvent(&ev, sizeof(ev))) {
            if (ev.eventType == vr::VREvent_Quit) {
                vr::VRSystem()->AcknowledgeQuit_Exiting();
                g_stop = 1;
            }
        }
        if (g_stop) break;

        if (!test_pattern) {
            if (!shm && map_shm()) {
                shm->viewer_pid = uint32_t(getpid());
                __atomic_store_n(&shm->active, 1u, __ATOMIC_RELEASE);
                fprintf(stderr, "mapped shm hook_pid=%u\n", shm->hook_pid);
            }
            if (shm) {
                if (copy_slot(&shm->cams[0], incoming_l.data(), &last_fc[0]) &&
                    select_l.accept(last_fc[0], incoming_l.data())) {
                    left.swap(incoming_l);
                    has_left = true;
                    make_rgba_lut(compute_gain(left.data(), gain_l), tint_hue, lut_l);
                    need_upload = true;
                }
                if (copy_slot(&shm->cams[1], incoming_r.data(), &last_fc[1]) &&
                    select_r.accept(last_fc[1], incoming_r.data())) {
                    right.swap(incoming_r);
                    has_right = true;
                    make_rgba_lut(compute_gain(right.data(), gain_r), tint_hue, lut_r);
                    need_upload = true;
                }
            }
        }
        if (need_upload && now - last_present >= present_interval) {
            need_upload = false;
            if (test_pattern) {
                fill_test_pattern(rgba);
            } else {
                render_mirrors(left.data(), right.data(), lut_l, lut_r, positions, render_scratch, rgba);
            }
            auto pe2 = vk.present(overlay, rgba.data());
            if (pe2 != vr::VROverlayError_None) fprintf(stderr, "present err=%d\n", int(pe2));
            last_present = now;
            uploaded++;
            ++loopn;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_status).count() > 2000) {
            last_status = now;
            if (shm) {
                fprintf(stderr,
                        "up=%llu frames=%llu/%llu valid=%d/%d p99=%d/%d gains=%.2f/%.2f "
                        "parity=%d/%d pmean=%.1f,%.1f/%.1f,%.1f skip=%llu/%llu active=%u\n",
                        (unsigned long long)uploaded,
                        (unsigned long long)shm->cams[0].frame_count,
                        (unsigned long long)shm->cams[1].frame_count, int(has_left), int(has_right),
                        gain_l.last_p99, gain_r.last_p99, gain_l.gain, gain_r.gain,
                        select_l.chosen_parity, select_r.chosen_parity,
                        select_l.mean_ema[0], select_l.mean_ema[1],
                        select_r.mean_ema[0], select_r.mean_ema[1],
                        (unsigned long long)select_l.skipped, (unsigned long long)select_r.skipped,
                        __atomic_load_n(&shm->active, __ATOMIC_ACQUIRE));
            } else {
                fprintf(stderr, "up=%llu waiting-for-shm\n", (unsigned long long)uploaded);
            }
        }
        // Poll faster than the ~60-70 Hz camera stream so exposure pairs are not
        // aliased before selection; presentation remains capped to --fps above.
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    fprintf(stderr, "shutting down uploaded=%llu\n", (unsigned long long)uploaded);
    if (shm) {
        if (shm->viewer_pid == uint32_t(getpid())) {
            __atomic_store_n(&shm->active, 0u, __ATOMIC_RELEASE);
            shm->viewer_pid = 0;
        }
    }
    vr::VROverlay()->HideOverlay(overlay);
    vr::VROverlay()->DestroyOverlay(overlay);
    vr::VR_Shutdown();
    return 0;
}
