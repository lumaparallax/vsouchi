/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// V4L2-specific IPC command opcodes and payload structures.
#ifndef VSOUCHI_V4L2_H
#define VSOUCHI_V4L2_H

#include <stdint.h>

#define CMD_GET_CAPS            0x10
#define CMD_ENUM_FMT            0x11
#define CMD_G_FMT               0x12
#define CMD_S_FMT               0x13
#define CMD_TRY_FMT             0x14
#define CMD_ENUM_FRAMESIZES     0x15
#define CMD_ENUM_FRAMEINTERVALS 0x16
#define CMD_REQBUFS             0x17
#define CMD_QUERYBUF            0x18
#define CMD_QBUF                0x19
#define CMD_DQBUF               0x1A
#define CMD_STREAMON            0x1B
#define CMD_STREAMOFF           0x1C
#define CMD_CROPCAP             0x1E
#define CMD_G_PARM              0x1F
#define CMD_S_PARM              0x20
#define CMD_ENUM_INPUT          0x22
#define CMD_G_INPUT             0x23
#define CMD_S_INPUT             0x24
#define CMD_G_PRIORITY          0x25
#define CMD_S_PRIORITY          0x26

#define CMD_QUERYCTRL           0x30
#define CMD_G_CTRL              0x31
#define CMD_S_CTRL              0x32

typedef struct {
    char driver[16];
    char card[32];
    char bus_info[32];
    uint32_t version;
    uint32_t capabilities;
    uint32_t device_caps;
} IpcV4l2Caps;

typedef struct {
    uint32_t index;
    uint32_t type;
    uint32_t flags;
    char description[32];
    uint32_t pixelformat;
    uint32_t reserved[4];
} IpcV4l2FmtDesc;

typedef struct {
    uint32_t index;
    char name[32];
    uint32_t type;
} IpcV4l2Input;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;
    uint32_t field;
    uint32_t bytesperline;
    uint32_t sizeimage;
    uint32_t colorspace;
} IpcV4l2Format;

typedef struct {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t type;
    uint32_t width;
    uint32_t height;
    uint32_t reserved[4];
} IpcV4l2FrmSizeEnum;

typedef struct {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t type;
    uint32_t fps_numerator;
    uint32_t fps_denominator;
    uint32_t reserved[4];
} IpcV4l2FrmIvalEnum;

typedef struct {
    uint32_t id;
    int32_t value;
} IpcControlPayload;

typedef struct {
    uint32_t fps_numerator;
    uint32_t fps_denominator;
} IpcV4l2StreamParm;

typedef struct {
    uint32_t type;
    int32_t bounds_left, bounds_top, bounds_width, bounds_height;
    int32_t defrect_left, defrect_top, defrect_width, defrect_height;
    uint32_t pixelaspect_num, pixelaspect_denom;
} IpcV4l2CropCap;

typedef struct {
    uint32_t count;
    uint32_t type;
    uint32_t memory;
} IpcV4l2ReqBufs;

typedef struct {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags;
    uint32_t length;
    uint32_t offset;
    uint32_t memory;
    uint32_t sequence;
    uint64_t timestamp_ns;
} IpcV4l2Buffer;

typedef struct {
    uint32_t device_caps;
} IpcV4l2NodeMeta;

#endif // VSOUCHI_V4L2_H
