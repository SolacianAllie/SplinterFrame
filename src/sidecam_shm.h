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

#endif
