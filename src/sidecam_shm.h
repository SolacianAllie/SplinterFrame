// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef SIDECAM_SHM_H
#define SIDECAM_SHM_H

#include <stdint.h>

#define SIDECAM_PATH "/dev/shm/frame-sidecam"
#define SIDECAM_MAGIC 0x53444341u /* "SDCA" */
#define SIDECAM_VERSION 3u
#define SIDECAM_WIDTH 640
#define SIDECAM_HEIGHT 480
#define SIDECAM_STRIDE 640
#define SIDECAM_FRAME_SIZE (SIDECAM_WIDTH * SIDECAM_HEIGHT)

/* Short-lived lease used by the panel to let the preloaded vrcompositor hook
 * enable SteamVR's dashboard transform while in rotation-only 3DoF fallback.
 * heartbeat_ms==0 (or a stale monotonic timestamp) means normal behavior. */
#define NIGHTVISION_FALLBACK_PATH "/dev/shm/frame-nightvision-fallback"
#define NIGHTVISION_FALLBACK_MAGIC 0x4642564Eu /* "NVBF" */
#define NIGHTVISION_FALLBACK_VERSION 1u
#define NIGHTVISION_FALLBACK_LEASE_MS 1500u

typedef struct {
    volatile uint32_t write_lock;
    volatile uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t bytes_used;
    uint32_t reserved0;
    uint64_t timestamp_ns;
    uint64_t frame_count;
    uint8_t data[SIDECAM_FRAME_SIZE];
} SidecamCamSlot;

typedef struct {
    uint32_t magic;
    volatile uint32_t active;
    volatile uint32_t viewer_pid;
    uint32_t version;
    uint32_t hook_pid;
    uint32_t reserved;
    uint64_t total_frames[2];
    SidecamCamSlot cams[2]; /* 0 = upper_left /dev/video13, 1 = upper_right /dev/video9 */
} SidecamShm;

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t version;
    volatile uint32_t heartbeat_ms;
    volatile uint32_t pid;
} NightvisionFallbackCtl;

/* Short-lived manual-exposure lease shared by the panel/backend and the
 * preloaded XRService hook. The hook only patches DeckardCaptureSource's
 * exposure/gain and gamma vtable entries while enabled!=0 and heartbeat_ms is
 * fresh, forces cameraSet=0 so all tracking cameras get the same values, and
 * restores the original entries byte-for-byte when the lease is cleared or
 * expires. hook_pid/patch_active are written back by the hook for status. */
#define NIGHTVISION_EXPOSURE_PATH "/dev/shm/frame-nightvision-exposure"
#define NIGHTVISION_EXPOSURE_MAGIC 0x5845564Eu /* "NVEX" */
#define NIGHTVISION_EXPOSURE_VERSION 1u
#define NIGHTVISION_EXPOSURE_LEASE_MS 3000u
#define NIGHTVISION_EXPOSURE_MIN_US 1000u
#define NIGHTVISION_EXPOSURE_MAX_US 22000u
#define NIGHTVISION_EXPOSURE_DEFAULT_US 8330u

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t version;
    volatile uint32_t heartbeat_ms;
    volatile uint32_t pid;
    volatile uint32_t enabled;
    volatile uint32_t exposure_us;
    volatile uint32_t hook_pid;
    volatile uint32_t patch_active;
    volatile uint32_t reserved0;
    volatile uint32_t reserved1;
} NightvisionExposureCtl;

#endif
