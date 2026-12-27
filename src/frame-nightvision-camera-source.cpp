// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read/change SteamVR's private passthrough camera source selection.
//
// The Arcturus Vision colour module presents its own colour camera feed to
// SteamVR.  SplinterFrame uses this small helper while Night Vision is active
// to keep SteamVR on the Steam Frame's built-in IR camera source.  The helper
// only touches the 5-byte passthrough config through the private
// IVRCameraPassthroughInternal_001 interface after verifying that SteamVR's
// GetConfig/SetConfig methods match the known implementation.  If SteamVR
// changes them, it refuses to call through the vtable and exits with an error.

#include <openvr.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr const char* kInterface = "IVRCameraPassthroughInternal_001";
constexpr std::size_t kGetConfig = 9;
constexpr std::size_t kSetConfig = 10;
constexpr int kExitError = 1;
constexpr int kExitUsage = 2;
constexpr int kExitDisabled = 3;

struct CameraConfig {
    std::array<std::uint8_t, 5> bytes{};

    bool valid() const {
        for (std::uint8_t byte : bytes) {
            if (byte > 1) return false;
        }
        return true;
    }
};

// First instructions of CVRCameraPassthroughInternal::GetConfig and
// SetConfig verified against SteamVR's ARM64 vrclient.so builds (2.17.10 and
// build 1795640896).  Only position-independent words before the first
// branch-link are included.  These guard against vtable/method changes.
constexpr std::array<std::uint32_t, 6> kGetFingerprint = {
    0xa9bc7bfd,  // stp x29, x30, [sp, #-0x40]!
    0x910003fd,  // mov x29, sp
    0xa90153f3,  // stp x19, x20, [sp, #0x10]
    0xaa0103f3,  // mov x19, x1          (cfg)
    0x91006001,  // add x1, x0, #0x18    (shared state)
    0xb40002b3,  // cbz x19, ...         (null cfg returns only the flag)
};
constexpr std::array<std::uint32_t, 7> kSetFingerprint = {
    0xa9ba7bfd,  // stp x29, x30, [sp, #-0x60]!
    0x910003fd,  // mov x29, sp
    0xa90153f3,  // stp x19, x20, [sp, #0x10]
    0xaa0103f3,  // mov x19, x1          (cfg)
    0x91006001,  // add x1, x0, #0x18    (shared state)
    0x910083f4,  // add x20, sp, #0x20   (lock guard)
    0xaa1403e0,  // mov x0, x20
};

template <std::size_t N>
bool matches(const void* method, const std::array<std::uint32_t, N>& expected) {
    std::uint32_t words[N];
    std::memcpy(words, method, sizeof words);
    return std::memcmp(words, expected.data(), sizeof words) == 0;
}

using GetConfigFn = bool (*)(void* self, std::uint8_t* cfg);
using SetConfigFn = void (*)(void* self, const std::uint8_t* cfg);

class CameraClient {
public:
    CameraClient() = default;
    CameraClient(const CameraClient&) = delete;
    CameraClient& operator=(const CameraClient&) = delete;

    ~CameraClient() {
        if (system_ != nullptr) {
            vr::VR_Shutdown();
        }
    }

    bool init(std::string& error) {
        vr::EVRInitError vr_error = vr::VRInitError_None;
        system_ = vr::VR_Init(&vr_error, vr::VRApplication_Background);
        if (vr_error != vr::VRInitError_None || system_ == nullptr) {
            if (system_ != nullptr) {
                vr::VR_Shutdown();
                system_ = nullptr;
            }
            error = "could not connect to SteamVR as a background client: ";
            error += vr::VR_GetVRInitErrorAsEnglishDescription(vr_error);
            return false;
        }

        vr_error = vr::VRInitError_None;
        void* instance = vr::VR_GetGenericInterface(kInterface, &vr_error);
        if (instance == nullptr || vr_error != vr::VRInitError_None) {
            error = "private passthrough interface IVRCameraPassthroughInternal_001 unavailable";
            if (vr_error != vr::VRInitError_None) {
                error += ": ";
                error += vr::VR_GetVRInitErrorAsEnglishDescription(vr_error);
            }
            return false;
        }

        auto** methods = *static_cast<void***>(instance);
        if (methods == nullptr || methods[kGetConfig] == nullptr ||
            methods[kSetConfig] == nullptr) {
            error = "passthrough camera interface has no config methods";
            return false;
        }
        if (!matches(methods[kGetConfig], kGetFingerprint) ||
            !matches(methods[kSetConfig], kSetFingerprint)) {
            error = "SteamVR's passthrough camera interface does not match the verified "
                    "GetConfig/SetConfig implementation; refusing to call it";
            return false;
        }

        instance_ = instance;
        methods_ = methods;
        return true;
    }

    bool get(CameraConfig& config, std::string& error) {
        std::array<std::uint8_t, 5> raw{};
        raw.fill(0xff);
        const bool enabled_flag =
            reinterpret_cast<GetConfigFn>(methods_[kGetConfig])(instance_, raw.data());
        config.bytes = raw;
        if (!config.valid()) {
            error = "camera config read back non-boolean bytes";
            return false;
        }
        if (enabled_flag != (config.bytes[0] != 0)) {
            error = "camera config enabled flag disagrees with config bytes";
            return false;
        }
        return true;
    }

    bool set(const CameraConfig& config, std::string& error) {
        if (!config.valid()) {
            error = "refusing to write a non-boolean camera config";
            return false;
        }
        reinterpret_cast<SetConfigFn>(methods_[kSetConfig])(instance_, config.bytes.data());
        CameraConfig back{};
        if (!get(back, error)) return false;
        if (back.bytes != config.bytes) {
            error = "camera config did not read back as written";
            return false;
        }
        return true;
    }

private:
    vr::IVRSystem* system_ = nullptr;
    void* instance_ = nullptr;
    void** methods_ = nullptr;
};

void print_config(const CameraConfig& config, bool include_changed = false,
                  bool changed = false) {
    std::printf(
        "{\"enabled\":%u,\"stereo\":%u,\"rgb\":%u,"
        "\"disable_devignetting\":%u,\"sharpening\":%u",
        config.bytes[0], config.bytes[1], config.bytes[2], config.bytes[3], config.bytes[4]);
    if (include_changed) {
        std::printf(",\"changed\":%s", changed ? "true" : "false");
    }
    std::printf("}\n");
}

void print_error(const std::string& message) {
    std::fprintf(stderr, "frame-nightvision-camera-source: %s\n", message.c_str());
}

void print_usage() {
    std::fprintf(stderr,
                 "usage: frame-nightvision-camera-source get\n"
                 "       frame-nightvision-camera-source force-ir\n"
                 "       frame-nightvision-camera-source restore <enabled> <stereo> <rgb> "
                 "<disable_devignetting> <sharpening>\n");
}

bool parse_config_args(int argc, char** argv, CameraConfig& config,
                       std::string& error) {
    if (argc != 7) {
        error = "restore needs five 0/1 arguments";
        return false;
    }
    for (int i = 0; i < 5; ++i) {
        const char* arg = argv[i + 2];
        if (std::strcmp(arg, "0") == 0) {
            config.bytes[static_cast<std::size_t>(i)] = 0;
        } else if (std::strcmp(arg, "1") == 0) {
            config.bytes[static_cast<std::size_t>(i)] = 1;
        } else {
            error = "config bytes must each be 0 or 1";
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return kExitUsage;
    }

    const std::string command = argv[1];
    CameraConfig requested{};
    if (command == "restore") {
        std::string error;
        if (!parse_config_args(argc, argv, requested, error)) {
            print_error(error);
            return kExitUsage;
        }
    } else if ((command == "get" || command == "force-ir") && argc != 2) {
        print_usage();
        return kExitUsage;
    } else if (command != "get" && command != "force-ir" && command != "restore") {
        print_usage();
        return kExitUsage;
    }

    CameraClient client;
    std::string error;
    if (!client.init(error)) {
        print_error(error);
        return kExitError;
    }

    CameraConfig current{};
    if (!client.get(current, error)) {
        print_error(error);
        return kExitError;
    }

    if (command == "get") {
        print_config(current);
        return 0;
    }

    if (command == "force-ir") {
        if (current.bytes[2] == 0) {
            print_config(current, true, false);
            return 0;
        }
        // Match the reference behaviour: never write the config while
        // SteamVR reports the passthrough camera source disabled.
        if (current.bytes[0] == 0) {
            print_error("camera passthrough source is disabled; refusing to change it");
            return kExitDisabled;
        }
        CameraConfig target = current;
        target.bytes[2] = 0;
        if (!client.set(target, error)) {
            print_error(error);
            return kExitError;
        }
        CameraConfig verified{};
        if (!client.get(verified, error)) {
            print_error(error);
            return kExitError;
        }
        print_config(verified, true, true);
        return 0;
    }

    // restore
    if (current.bytes == requested.bytes) {
        print_config(current, true, false);
        return 0;
    }
    if (current.bytes[0] == 0) {
        print_error("camera passthrough source is disabled; refusing to change it");
        return kExitDisabled;
    }
    if (!client.set(requested, error)) {
        print_error(error);
        return kExitError;
    }
    CameraConfig verified{};
    if (!client.get(verified, error)) {
        print_error(error);
        return kExitError;
    }
    print_config(verified, true, true);
    return 0;
}
