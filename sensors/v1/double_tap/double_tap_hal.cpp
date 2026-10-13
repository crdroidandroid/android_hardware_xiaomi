/*
 * Copyright (C) 2022 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "sensors.double_tap"

#include <errno.h>
#include <fcntl.h>
#include <hardware/sensors.h>
#include <log/log.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <utils/SystemClock.h>

static const char *double_tap_pressed_path = "/sys/devices/platform/goodix_ts.0/double_tap_pressed";
static const char *double_tap_enabled_path = "/sys/devices/platform/goodix_ts.0/double_tap_enabled";

static struct sensor_t double_tap_sensor = {
        .name = "dt2w Sensor",
        .vendor = "The LineageOS Project",
        .version = 1,
        .handle = 0,
        .type = SENSOR_TYPE_DEVICE_PRIVATE_BASE + 1,
        .maxRange = 2048.0f,
        .resolution = 1.0f,
        .power = 0,
        .minDelay = -1,
        .fifoReservedEventCount = 0,
        .fifoMaxEventCount = 0,
        .stringType = "org.lineageos.sensor.double_tap",
        .requiredPermission = "",
        .maxDelay = 0,
        .flags = SENSOR_FLAG_ONE_SHOT_MODE | SENSOR_FLAG_WAKE_UP,
        .reserved = {},
};

struct double_tap_context_t {
    sensors_poll_device_1_t device;
    int fd, fd_enable;
};

static int double_tap_read_line(int fd, char* buf, size_t len) {
    int rc;

    rc = lseek(fd, 0, SEEK_SET);
    if (rc < 0) {
        ALOGE("Failed to seek: %d", -errno);
        return rc;
    }

    rc = read(fd, buf, len);
    if (rc < 0) {
        ALOGE("Failed to read: %d", -errno);
        return rc;
    }

    return rc;
}

static int double_tap_read_state(int fd) {
    int rc, state = 0;
    char buf[64];

    rc = double_tap_read_line(fd, buf, sizeof(buf));
    if (rc > 0) {
        rc = sscanf(buf, "%d", &state);
        if (rc != 1) {
            ALOGE("Failed to parse double_tap_pressed: %d", rc);
            state = 0;
        }
    }

    return state;
}

static int double_tap_wait_event(int fd, int timeout) {
    struct pollfd fds = {
            .fd = fd,
            .events = POLLERR | POLLPRI,
            .revents = 0,
    };
    int rc;

    do {
        rc = poll(&fds, 1, timeout);
    } while (rc < 0 && errno == EINTR);

    return rc;
}

static void double_tap_flush_events(int fd) {
    char buf[64];

    while (double_tap_wait_event(fd, 0) > 0) {
        double_tap_read_line(fd, buf, sizeof(buf));
    }
}

static int double_tap_close(struct hw_device_t* dev) {
    double_tap_context_t* ctx = reinterpret_cast<double_tap_context_t*>(dev);

    if (ctx) {
        if (ctx->fd >= 0) close(ctx->fd);
        if (ctx->fd_enable >= 0) close(ctx->fd_enable);
        delete ctx;
    }

    return 0;
}

static int double_tap_activate(struct sensors_poll_device_t* dev, int handle, int enabled) {
    double_tap_context_t* ctx = reinterpret_cast<double_tap_context_t*>(dev);

    if (!ctx || handle) {
        return -EINVAL;
    }

    if (ctx->fd < 0) return 0;

    /*
     * Open the enable node here rather than in open_sensors(): the HAL can
     * start before init hands the node to system in "on boot".
     */
    if (ctx->fd_enable < 0) ctx->fd_enable = open(double_tap_enabled_path, O_WRONLY);
    if (ctx->fd_enable < 0)
        ALOGE("Failed to open double_tap_enabled: %d", -errno);
    else
        write(ctx->fd_enable, enabled ? "1" : "0", 1);

    // Flush any pending events
    if (enabled) double_tap_flush_events(ctx->fd);

    return 0;
}

static int double_tap_setDelay(struct sensors_poll_device_t* dev, int handle, int64_t /* ns */) {
    double_tap_context_t* ctx = reinterpret_cast<double_tap_context_t*>(dev);

    if (!ctx || handle) {
        return -EINVAL;
    }

    return 0;
}

static int double_tap_poll(struct sensors_poll_device_t* dev, sensors_event_t* data, int /* count */) {
    double_tap_context_t* ctx = reinterpret_cast<double_tap_context_t*>(dev);

    if (!ctx) {
        return -EINVAL;
    }

    int double_tap_state = 0;

    // Kernel without the node: the sensor is not listed, never report
    while (ctx->fd < 0) pause();

    do {
        int rc = double_tap_wait_event(ctx->fd, -1);
        if (rc < 0) {
            ALOGE("Failed to poll double_tap_pressed: %d", -errno);
            return -errno;
        } else if (rc > 0) {
            double_tap_state = double_tap_read_state(ctx->fd);
        }
    } while (!double_tap_state);

    memset(data, 0, sizeof(sensors_event_t));
    data->version = sizeof(sensors_event_t);
    data->sensor = double_tap_sensor.handle;
    data->type = double_tap_sensor.type;
    data->timestamp = ::android::elapsedRealtimeNano();

    return 1;
}

static int double_tap_batch(struct sensors_poll_device_1* /* dev */, int /* handle */, int /* flags */,
                       int64_t /* period_ns */, int64_t /* max_ns */) {
    return 0;
}

static int double_tap_flush(struct sensors_poll_device_1* /* dev */, int /* handle */) {
    return -EINVAL;
}

static int open_sensors(const struct hw_module_t* module, const char* /* name */,
                        struct hw_device_t** device) {
    double_tap_context_t* ctx = new double_tap_context_t();

    memset(ctx, 0, sizeof(double_tap_context_t));
    ctx->device.common.tag = HARDWARE_DEVICE_TAG;
    ctx->device.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    ctx->device.common.module = const_cast<hw_module_t*>(module);
    ctx->device.common.close = double_tap_close;
    ctx->device.activate = double_tap_activate;
    ctx->device.setDelay = double_tap_setDelay;
    ctx->device.poll = double_tap_poll;
    ctx->device.batch = double_tap_batch;
    ctx->device.flush = double_tap_flush;

    /*
     * Kernels without the goodix_ts.0 node (msm-5.4) get no sensor; the
     * device still opens, as the multihal keeps the opened sub-HALs
     * parallel to its module list.
     */
    ctx->fd = -1;
    ctx->fd_enable = -1;
    if (access(double_tap_pressed_path, F_OK) == 0) {
        for (int retries = 0; retries < 5; retries++) {
            ctx->fd = open(double_tap_pressed_path, O_RDONLY);
            if (ctx->fd >= 0) break;
            sleep(1);
        }
        if (ctx->fd < 0)
            ALOGE("Failed to open double_tap_pressed: %d", -errno);
    } else {
        ALOGI("No double_tap node, not providing the sensor");
    }

    *device = &ctx->device.common;

    return 0;
}

static struct hw_module_methods_t double_tap_module_methods = {
        .open = open_sensors,
};

static int double_tap_get_sensors_list(struct sensors_module_t*, struct sensor_t const** list) {
    *list = &double_tap_sensor;

    return access(double_tap_pressed_path, F_OK) == 0 ? 1 : 0;
}

static int double_tap_set_operation_mode(unsigned int mode) {
    return !mode ? 0 : -EINVAL;
}

struct sensors_module_t HAL_MODULE_INFO_SYM = {
        .common = {.tag = HARDWARE_MODULE_TAG,
                   .version_major = 1,
                   .version_minor = 0,
                   .id = SENSORS_HARDWARE_MODULE_ID,
                   .name = "dt2w Sensor module",
                   .author = "Ivan Vecera",
                   .methods = &double_tap_module_methods,
                   .dso = NULL,
                   .reserved = {0}},
        .get_sensors_list = double_tap_get_sensors_list,
        .set_operation_mode = double_tap_set_operation_mode,
};
