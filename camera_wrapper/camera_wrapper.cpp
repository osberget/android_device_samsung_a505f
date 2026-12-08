/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "CameraWrapperExynos9610"

#include <dlfcn.h>
#include <errno.h>
#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <log/log.h>
#include <stdlib.h>
#include <string.h>
#include <system/camera_metadata.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern camera_module_t HAL_MODULE_INFO_SYM;

namespace {

#ifdef __LP64__
constexpr const char* kStockHalPath = "/vendor/lib64/hw/camera.exynos9610.stock.so";
#else
constexpr const char* kStockHalPath = "/vendor/lib/hw/camera.exynos9610.stock.so";
#endif

// Samsung's camera3_stream_t has `char pad[2]` right after `usage`.
struct SamsungCamera3Stream {
    int stream_type;
    uint32_t width;
    uint32_t height;
    int format;
    uint32_t usage;
    char pad[2];
    uint32_t max_buffers;
    void* priv;
    android_dataspace_t data_space;
    int rotation;
    const char* physical_camera_id;
    void* reserved[6];
};

struct WrappedCameraDevice {
    camera3_device_t base;
    camera3_device_t* stock;
    camera3_device_ops_t ops;
    const camera3_callback_ops_t* framework_cb;
    camera3_callback_ops_t stock_cb;
    std::mutex lock;
    std::unordered_map<camera3_stream_t*, std::unique_ptr<SamsungCamera3Stream>> aosp_to_samsung;
    std::unordered_map<SamsungCamera3Stream*, camera3_stream_t*> samsung_to_aosp;
};

static void* g_stock_handle = nullptr;
static camera_module_t* g_stock_module = nullptr;
static std::once_flag g_load_once;
static int g_stock_num_cameras = 0;
static int g_total_cameras = 0;
static int g_ultrawide_virtual_id = -1;
static int g_ultrawide_stock_id = -1;

static int map_virtual_to_stock_id(int camera_id) {
    if (g_ultrawide_virtual_id >= 0 && camera_id == g_ultrawide_virtual_id) {
        return g_ultrawide_stock_id;
    }
    return camera_id;
}

static std::string map_virtual_to_stock_id_str(const char* id) {
    if (!id) return "";
    char* end = nullptr;
    long parsed = strtol(id, &end, 10);
    if (end != id && *end == '\0' && g_ultrawide_virtual_id >= 0 &&
        parsed == g_ultrawide_virtual_id) {
        return std::to_string(g_ultrawide_stock_id);
    }
    return std::string(id);
}

static WrappedCameraDevice* to_wrapped(const struct camera3_device* dev) {
    return reinterpret_cast<WrappedCameraDevice*>(const_cast<struct camera3_device*>(dev));
}

static WrappedCameraDevice* cb_to_wrapped(const camera3_callback_ops_t* cb) {
    return reinterpret_cast<WrappedCameraDevice*>(
            reinterpret_cast<char*>(const_cast<camera3_callback_ops_t*>(cb)) -
            offsetof(WrappedCameraDevice, stock_cb));
}

static camera3_stream_t* translate_to_aosp(WrappedCameraDevice* w, camera3_stream_t* s) {
    if (!s) return nullptr;
    std::lock_guard<std::mutex> guard(w->lock);
    auto it = w->samsung_to_aosp.find(reinterpret_cast<SamsungCamera3Stream*>(s));
    return (it != w->samsung_to_aosp.end()) ? it->second : s;
}

static camera3_stream_t* translate_to_samsung(WrappedCameraDevice* w, camera3_stream_t* s) {
    if (!s) return nullptr;
    std::lock_guard<std::mutex> guard(w->lock);
    auto it = w->aosp_to_samsung.find(s);
    return (it != w->aosp_to_samsung.end()) ? reinterpret_cast<camera3_stream_t*>(it->second.get())
                                             : s;
}

static void wrapped_process_capture_result(const camera3_callback_ops_t* cb,
                                           const camera3_capture_result_t* result) {
    WrappedCameraDevice* w = cb_to_wrapped(cb);
    camera3_capture_result_t res = *result;
    camera3_stream_buffer_t in_buf;
    std::vector<camera3_stream_buffer_t> out_bufs;

    if (result->input_buffer) {
        in_buf = *result->input_buffer;
        in_buf.stream = translate_to_aosp(w, in_buf.stream);
        res.input_buffer = &in_buf;
    }

    if (result->num_output_buffers > 0 && result->output_buffers) {
        out_bufs.assign(result->output_buffers,
                        result->output_buffers + result->num_output_buffers);
        for (auto& buf : out_bufs) {
            buf.stream = translate_to_aosp(w, buf.stream);
        }
        res.output_buffers = out_bufs.data();
    }

    w->framework_cb->process_capture_result(w->framework_cb, &res);
}

static void wrapped_notify(const camera3_callback_ops_t* cb, const camera3_notify_msg_t* msg) {
    WrappedCameraDevice* w = cb_to_wrapped(cb);
    camera3_notify_msg_t m = *msg;
    if (m.type == CAMERA3_MSG_ERROR && m.message.error.error_stream) {
        m.message.error.error_stream = translate_to_aosp(w, m.message.error.error_stream);
    }
    w->framework_cb->notify(w->framework_cb, &m);
}

static int wrapped_initialize(const struct camera3_device* dev,
                              const camera3_callback_ops_t* callback_ops) {
    WrappedCameraDevice* w = to_wrapped(dev);
    w->framework_cb = callback_ops;
    w->stock_cb.process_capture_result = wrapped_process_capture_result;
    w->stock_cb.notify = wrapped_notify;
    return w->stock->ops->initialize(w->stock, &w->stock_cb);
}

static int wrapped_configure_streams(const struct camera3_device* dev,
                                     camera3_stream_configuration_t* stream_list) {
    WrappedCameraDevice* w = to_wrapped(dev);
    std::vector<camera3_stream_t*> samsung_ptrs(stream_list->num_streams, nullptr);

    {
        std::lock_guard<std::mutex> guard(w->lock);
        w->aosp_to_samsung.clear();
        w->samsung_to_aosp.clear();
        for (uint32_t i = 0; i < stream_list->num_streams; ++i) {
            camera3_stream_t* aosp = stream_list->streams[i];
            auto sam = std::make_unique<SamsungCamera3Stream>();
            memset(sam.get(), 0, sizeof(*sam));
            sam->stream_type = aosp->stream_type;
            sam->width = aosp->width;
            sam->height = aosp->height;
            sam->format = aosp->format;
            sam->usage = aosp->usage;
            sam->max_buffers = aosp->max_buffers;
            sam->priv = aosp->priv;
            sam->data_space = aosp->data_space;
            sam->rotation = aosp->rotation;
            sam->physical_camera_id = aosp->physical_camera_id;
            memcpy(sam->reserved, aosp->reserved, sizeof(sam->reserved));

            samsung_ptrs[i] = reinterpret_cast<camera3_stream_t*>(sam.get());
            w->samsung_to_aosp[sam.get()] = aosp;
            w->aosp_to_samsung[aosp] = std::move(sam);
        }
    }

    camera3_stream_configuration_t sam_cfg = *stream_list;
    sam_cfg.streams = samsung_ptrs.data();
    int ret = w->stock->ops->configure_streams(w->stock, &sam_cfg);

    {
        std::lock_guard<std::mutex> guard(w->lock);
        for (uint32_t i = 0; i < stream_list->num_streams; ++i) {
            camera3_stream_t* aosp = stream_list->streams[i];
            auto it = w->aosp_to_samsung.find(aosp);
            if (it != w->aosp_to_samsung.end()) {
                aosp->usage = it->second->usage;
                aosp->max_buffers = it->second->max_buffers;
                aosp->priv = it->second->priv;
                aosp->data_space = it->second->data_space;
            }
        }
    }
    return ret;
}

static const camera_metadata_t* wrapped_construct_default_request_settings(
        const struct camera3_device* dev, int type) {
    WrappedCameraDevice* w = to_wrapped(dev);
    return w->stock->ops->construct_default_request_settings(w->stock, type);
}

static int wrapped_process_capture_request(const struct camera3_device* dev,
                                           camera3_capture_request_t* request) {
    WrappedCameraDevice* w = to_wrapped(dev);
    camera3_capture_request_t req = *request;
    camera3_stream_buffer_t in_buf;
    std::vector<camera3_stream_buffer_t> out_bufs;

    if (request->input_buffer) {
        in_buf = *request->input_buffer;
        in_buf.stream = translate_to_samsung(w, in_buf.stream);
        req.input_buffer = &in_buf;
    }

    if (request->num_output_buffers > 0 && request->output_buffers) {
        out_bufs.assign(request->output_buffers,
                        request->output_buffers + request->num_output_buffers);
        for (auto& buf : out_bufs) {
            buf.stream = translate_to_samsung(w, buf.stream);
        }
        req.output_buffers = out_bufs.data();
    }

    return w->stock->ops->process_capture_request(w->stock, &req);
}

static void wrapped_dump(const struct camera3_device* dev, int fd) {
    WrappedCameraDevice* w = to_wrapped(dev);
    if (w->stock->ops->dump) {
        w->stock->ops->dump(w->stock, fd);
    }
}

static int wrapped_flush(const struct camera3_device* dev) {
    WrappedCameraDevice* w = to_wrapped(dev);
    return w->stock->ops->flush ? w->stock->ops->flush(w->stock) : 0;
}

static int wrapped_close(struct hw_device_t* device) {
    WrappedCameraDevice* w = reinterpret_cast<WrappedCameraDevice*>(device);
    int ret = 0;
    if (w->stock && w->stock->common.close) {
        ret = w->stock->common.close(&w->stock->common);
    }
    delete w;
    return ret;
}

static int wrapped_open(const struct hw_module_t* module, const char* id,
                        struct hw_device_t** device) {
    if (!g_stock_module || !g_stock_module->common.methods ||
        !g_stock_module->common.methods->open) {
        return -ENODEV;
    }

    std::string mapped_id = map_virtual_to_stock_id_str(id);
    hw_device_t* stock_hw_dev = nullptr;
    int ret = g_stock_module->common.methods->open(&g_stock_module->common, mapped_id.c_str(),
                                                   &stock_hw_dev);
    if (ret != 0 || !stock_hw_dev) {
        return ret;
    }

    camera3_device_t* stock_cam = reinterpret_cast<camera3_device_t*>(stock_hw_dev);
    auto* w = new WrappedCameraDevice();
    memset(&w->base, 0, sizeof(w->base));
    w->stock = stock_cam;
    w->base.common = stock_cam->common;
    w->base.common.module = const_cast<hw_module_t*>(module);
    w->base.common.close = wrapped_close;

    memset(&w->ops, 0, sizeof(w->ops));
    w->ops.initialize = wrapped_initialize;
    w->ops.configure_streams = wrapped_configure_streams;
    w->ops.construct_default_request_settings = wrapped_construct_default_request_settings;
    w->ops.process_capture_request = wrapped_process_capture_request;
    w->ops.dump = wrapped_dump;
    w->ops.flush = wrapped_flush;
    w->base.ops = &w->ops;

    *device = &w->base.common;
    return 0;
}

static struct hw_module_methods_t g_module_methods = {
    .open = wrapped_open,
};

static int wrapped_get_number_of_cameras(void) {
    return g_stock_module ? g_total_cameras : 0;
}

static int wrapped_get_camera_info(int camera_id, struct camera_info* info) {
    if (!g_stock_module) return -ENODEV;
    return g_stock_module->get_camera_info(map_virtual_to_stock_id(camera_id), info);
}

static int wrapped_set_callbacks(const camera_module_callbacks_t* callbacks) {
    return g_stock_module ? g_stock_module->set_callbacks(callbacks) : -ENODEV;
}

static void wrapped_get_vendor_tag_ops(vendor_tag_ops_t* ops) {
    if (g_stock_module && g_stock_module->get_vendor_tag_ops) {
        g_stock_module->get_vendor_tag_ops(ops);
    }
}

static int wrapped_open_legacy(const struct hw_module_t* /*module*/, const char* id,
                               uint32_t halVersion, struct hw_device_t** device) {
    if (!g_stock_module || !g_stock_module->open_legacy) return -ENOSYS;
    return g_stock_module->open_legacy(&g_stock_module->common, id, halVersion, device);
}

static int wrapped_set_torch_mode(const char* camera_id, bool enabled) {
    if (!g_stock_module || !g_stock_module->set_torch_mode) return -ENOSYS;
    std::string mapped_id = map_virtual_to_stock_id_str(camera_id);
    return g_stock_module->set_torch_mode(mapped_id.c_str(), enabled);
}

static int wrapped_init() {
    if (!g_stock_module) return -ENODEV;
    return g_stock_module->init ? g_stock_module->init() : 0;
}

static int wrapped_get_physical_camera_info(int physical_camera_id,
                                            camera_metadata_t** static_metadata) {
    if (!g_stock_module || !g_stock_module->get_physical_camera_info) return -ENOSYS;
    return g_stock_module->get_physical_camera_info(physical_camera_id, static_metadata);
}

static int wrapped_is_stream_combination_supported(int camera_id,
                                                   const camera_stream_combination_t* streams) {
    if (!g_stock_module || !g_stock_module->is_stream_combination_supported) return -ENOSYS;
    return g_stock_module->is_stream_combination_supported(map_virtual_to_stock_id(camera_id),
                                                           streams);
}

static void wrapped_notify_device_state_change(uint64_t newState) {
    if (g_stock_module && g_stock_module->notify_device_state_change) {
        g_stock_module->notify_device_state_change(newState);
    }
}

static void load_stock_hal() {
    std::call_once(g_load_once, []() {
        g_stock_handle = dlopen(kStockHalPath, RTLD_NOW);
        if (!g_stock_handle) {
            ALOGE("Failed to dlopen %s: %s", kStockHalPath, dlerror());
            return;
        }
        g_stock_module = reinterpret_cast<camera_module_t*>(
                dlsym(g_stock_handle, HAL_MODULE_INFO_SYM_AS_STR));
        if (!g_stock_module) {
            ALOGE("Failed to dlsym %s from %s", HAL_MODULE_INFO_SYM_AS_STR, kStockHalPath);
            return;
        }
        HAL_MODULE_INFO_SYM.common.module_api_version = g_stock_module->common.module_api_version;
        HAL_MODULE_INFO_SYM.common.hal_api_version = g_stock_module->common.hal_api_version;
        HAL_MODULE_INFO_SYM.common.name = g_stock_module->common.name;
        HAL_MODULE_INFO_SYM.common.author = g_stock_module->common.author;
        if (!g_stock_module->open_legacy) HAL_MODULE_INFO_SYM.open_legacy = nullptr;
        if (!g_stock_module->set_torch_mode) HAL_MODULE_INFO_SYM.set_torch_mode = nullptr;
        if (!g_stock_module->init) HAL_MODULE_INFO_SYM.init = nullptr;
        if (!g_stock_module->get_physical_camera_info) {
            HAL_MODULE_INFO_SYM.get_physical_camera_info = nullptr;
        }
        if (!g_stock_module->is_stream_combination_supported) {
            HAL_MODULE_INFO_SYM.is_stream_combination_supported = nullptr;
        }
        if (!g_stock_module->notify_device_state_change) {
            HAL_MODULE_INFO_SYM.notify_device_state_change = nullptr;
        }
        g_stock_num_cameras = g_stock_module->get_number_of_cameras();
        g_total_cameras = g_stock_num_cameras;
        for (int cand_id : {50, 52}) {
            struct camera_info info;
            memset(&info, 0, sizeof(info));
            if (g_stock_module->get_camera_info(cand_id, &info) == 0 &&
                info.facing == CAMERA_FACING_BACK && info.static_camera_characteristics != nullptr) {
                camera_metadata_ro_entry_t entry;
                if (find_camera_metadata_ro_entry(info.static_camera_characteristics,
                                                  ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
                                                  &entry) == 0 &&
                    entry.count >= 2 &&
                    static_cast<int64_t>(entry.data.i32[0]) * entry.data.i32[1] >= 3200 * 2400) {
                    g_ultrawide_stock_id = cand_id;
                    g_ultrawide_virtual_id = g_total_cameras++;
                    ALOGI("Exposing ultrawide stock camera %d as virtual camera %d (%dx%d)",
                          cand_id, g_ultrawide_virtual_id, entry.data.i32[0], entry.data.i32[1]);
                    break;
                }
            }
        }
        ALOGI("Loaded stock camera HAL %s (module_api_version=0x%x, cameras=%d)", kStockHalPath,
              HAL_MODULE_INFO_SYM.common.module_api_version, g_total_cameras);
    });
}

__attribute__((constructor)) static void on_load() {
    load_stock_hal();
}

}  // namespace

camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_5,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "Samsung Exynos9610 Camera Wrapper",
        .author = "LineageOS",
        .methods = &g_module_methods,
        .dso = nullptr,
        .reserved = {0},
    },
    .get_number_of_cameras = wrapped_get_number_of_cameras,
    .get_camera_info = wrapped_get_camera_info,
    .set_callbacks = wrapped_set_callbacks,
    .get_vendor_tag_ops = wrapped_get_vendor_tag_ops,
    .open_legacy = wrapped_open_legacy,
    .set_torch_mode = wrapped_set_torch_mode,
    .init = wrapped_init,
    .get_physical_camera_info = wrapped_get_physical_camera_info,
    .is_stream_combination_supported = wrapped_is_stream_combination_supported,
    .notify_device_state_change = wrapped_notify_device_state_change,
    .reserved = {0},
};
