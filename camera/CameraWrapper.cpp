/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Wrapper around the NVIDIA camera.tegra HAL.
 *
 * The HAL advertises the HIGH_QUALITY noise reduction mode and puts it in
 * its own still capture template, but rejects every request that uses it
 * (NvError_BadParameter from issueCaptureRequest). Hide the mode and map
 * requests for it to FAST so that still capture works.
 */

#define LOG_TAG "CameraWrapper"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <mutex>
#include <unordered_map>

#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <system/camera_metadata.h>

namespace {

constexpr char kRealModulePath[] = "/vendor/lib64/hw/camera.tegra.so";

camera_module_t* gRealModule = nullptr;

std::mutex gStaticInfoLock;
std::unordered_map<int, camera_metadata_t*> gStaticInfo;

struct WrapperDevice {
    camera3_device_t base;  // Must be first.
    camera3_device_ops_t ops;
    camera3_device_t* real;
    std::mutex templateLock;
    camera_metadata_t* templates[CAMERA3_TEMPLATE_COUNT];
};

WrapperDevice* toWrapper(const camera3_device_t* dev) {
    return reinterpret_cast<WrapperDevice*>(const_cast<camera3_device_t*>(dev));
}

camera3_device_t* toReal(const camera3_device_t* dev) {
    return toWrapper(dev)->real;
}

bool hasHighQualityNr(const camera_metadata_t* settings) {
    camera_metadata_ro_entry_t entry;
    if (find_camera_metadata_ro_entry(settings, ANDROID_NOISE_REDUCTION_MODE, &entry) != 0 ||
        entry.count != 1) {
        return false;
    }
    return entry.data.u8[0] == ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY;
}

// Returns a copy of settings with HIGH_QUALITY noise reduction mapped to
// FAST, or nullptr if settings do not use it.
camera_metadata_t* fixupSettings(const camera_metadata_t* settings) {
    if (settings == nullptr || !hasHighQualityNr(settings)) {
        return nullptr;
    }

    camera_metadata_t* copy = clone_camera_metadata(settings);
    if (copy == nullptr) {
        return nullptr;
    }

    camera_metadata_entry_t entry;
    if (find_camera_metadata_entry(copy, ANDROID_NOISE_REDUCTION_MODE, &entry) == 0) {
        uint8_t mode = ANDROID_NOISE_REDUCTION_MODE_FAST;
        update_camera_metadata_entry(copy, entry.index, &mode, 1, nullptr);
    }
    return copy;
}

/*
 * camera3_device_ops
 */

int wrapInitialize(const camera3_device_t* dev, const camera3_callback_ops_t* callbackOps) {
    camera3_device_t* real = toReal(dev);
    return real->ops->initialize(real, callbackOps);
}

int wrapConfigureStreams(const camera3_device_t* dev, camera3_stream_configuration_t* streamList) {
    camera3_device_t* real = toReal(dev);
    return real->ops->configure_streams(real, streamList);
}

int wrapRegisterStreamBuffers(const camera3_device_t* dev,
                              const camera3_stream_buffer_set_t* bufferSet) {
    camera3_device_t* real = toReal(dev);
    return real->ops->register_stream_buffers(real, bufferSet);
}

const camera_metadata_t* wrapConstructDefaultRequestSettings(const camera3_device_t* dev,
                                                             int type) {
    WrapperDevice* wrapper = toWrapper(dev);
    camera3_device_t* real = wrapper->real;
    const camera_metadata_t* settings = real->ops->construct_default_request_settings(real, type);
    if (settings == nullptr || type < 0 || type >= CAMERA3_TEMPLATE_COUNT) {
        return settings;
    }

    std::lock_guard<std::mutex> lock(wrapper->templateLock);
    if (wrapper->templates[type] == nullptr) {
        wrapper->templates[type] = fixupSettings(settings);
    }
    return wrapper->templates[type] != nullptr ? wrapper->templates[type] : settings;
}

int wrapProcessCaptureRequest(const camera3_device_t* dev, camera3_capture_request_t* request) {
    camera3_device_t* real = toReal(dev);
    camera_metadata_t* fixed = request != nullptr ? fixupSettings(request->settings) : nullptr;
    if (fixed == nullptr) {
        return real->ops->process_capture_request(real, request);
    }

    // The HAL copies the settings before returning, so a temporary is fine.
    camera3_capture_request_t fixedRequest = *request;
    fixedRequest.settings = fixed;
    int ret = real->ops->process_capture_request(real, &fixedRequest);
    free_camera_metadata(fixed);
    return ret;
}

void wrapGetMetadataVendorTagOps(const camera3_device_t* dev, vendor_tag_query_ops_t* ops) {
    camera3_device_t* real = toReal(dev);
    real->ops->get_metadata_vendor_tag_ops(real, ops);
}

void wrapDump(const camera3_device_t* dev, int fd) {
    camera3_device_t* real = toReal(dev);
    real->ops->dump(real, fd);
}

int wrapFlush(const camera3_device_t* dev) {
    camera3_device_t* real = toReal(dev);
    return real->ops->flush(real);
}

void wrapSignalStreamFlush(const camera3_device_t* dev, uint32_t numStreams,
                           const camera3_stream_t* const* streams) {
    camera3_device_t* real = toReal(dev);
    real->ops->signal_stream_flush(real, numStreams, streams);
}

int wrapIsReconfigurationRequired(const camera3_device_t* dev,
                                  const camera_metadata_t* oldSessionParams,
                                  const camera_metadata_t* newSessionParams) {
    camera3_device_t* real = toReal(dev);
    return real->ops->is_reconfiguration_required(real, oldSessionParams, newSessionParams);
}

int wrapClose(hw_device_t* device) {
    WrapperDevice* wrapper = reinterpret_cast<WrapperDevice*>(device);
    int ret = wrapper->real->common.close(&wrapper->real->common);
    for (camera_metadata_t* settings : wrapper->templates) {
        if (settings != nullptr) {
            free_camera_metadata(settings);
        }
    }
    delete wrapper;
    return ret;
}

int wrapOpen(const hw_module_t* module, const char* id, hw_device_t** device) {
    if (gRealModule == nullptr) {
        return -ENODEV;
    }

    hw_device_t* realDevice = nullptr;
    int ret = gRealModule->common.methods->open(&gRealModule->common, id, &realDevice);
    if (ret != 0 || realDevice == nullptr) {
        return ret != 0 ? ret : -ENODEV;
    }

    if (realDevice->version < CAMERA_DEVICE_API_VERSION_3_0) {
        ALOGW("Camera %s: device version 0x%x not wrapped", id, realDevice->version);
        *device = realDevice;
        return 0;
    }

    camera3_device_t* real = reinterpret_cast<camera3_device_t*>(realDevice);
    WrapperDevice* wrapper = new WrapperDevice();
    wrapper->real = real;
    wrapper->base.common = real->common;
    wrapper->base.common.module = const_cast<hw_module_t*>(module);
    wrapper->base.common.close = wrapClose;
    wrapper->base.priv = real->priv;

    // Forward only what the HAL implements.
    const camera3_device_ops_t* ops = real->ops;
    wrapper->ops = *ops;
    if (ops->initialize) wrapper->ops.initialize = wrapInitialize;
    if (ops->configure_streams) wrapper->ops.configure_streams = wrapConfigureStreams;
    if (ops->register_stream_buffers)
        wrapper->ops.register_stream_buffers = wrapRegisterStreamBuffers;
    if (ops->construct_default_request_settings)
        wrapper->ops.construct_default_request_settings = wrapConstructDefaultRequestSettings;
    if (ops->process_capture_request)
        wrapper->ops.process_capture_request = wrapProcessCaptureRequest;
    if (ops->get_metadata_vendor_tag_ops)
        wrapper->ops.get_metadata_vendor_tag_ops = wrapGetMetadataVendorTagOps;
    if (ops->dump) wrapper->ops.dump = wrapDump;
    if (ops->flush) wrapper->ops.flush = wrapFlush;
    if (ops->signal_stream_flush) wrapper->ops.signal_stream_flush = wrapSignalStreamFlush;
    if (ops->is_reconfiguration_required)
        wrapper->ops.is_reconfiguration_required = wrapIsReconfigurationRequired;
    wrapper->base.ops = &wrapper->ops;

    *device = &wrapper->base.common;
    return 0;
}

/*
 * camera_module_t
 */

int wrapGetNumberOfCameras() {
    return gRealModule != nullptr ? gRealModule->get_number_of_cameras() : 0;
}

int wrapGetCameraInfo(int cameraId, camera_info_t* info) {
    if (gRealModule == nullptr) {
        return -ENODEV;
    }

    int ret = gRealModule->get_camera_info(cameraId, info);
    if (ret != 0 || info->static_camera_characteristics == nullptr) {
        return ret;
    }

    std::lock_guard<std::mutex> lock(gStaticInfoLock);
    auto it = gStaticInfo.find(cameraId);
    if (it == gStaticInfo.end()) {
        camera_metadata_t* copy = clone_camera_metadata(info->static_camera_characteristics);
        if (copy == nullptr) {
            return ret;
        }

        camera_metadata_entry_t entry;
        if (find_camera_metadata_entry(
                    copy, ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, &entry) == 0) {
            uint8_t modes[8];
            size_t count = 0;
            for (size_t i = 0; i < entry.count && count < sizeof(modes); i++) {
                if (entry.data.u8[i] != ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY) {
                    modes[count++] = entry.data.u8[i];
                }
            }
            update_camera_metadata_entry(copy, entry.index, modes, count, nullptr);
        }
        it = gStaticInfo.emplace(cameraId, copy).first;
    }

    info->static_camera_characteristics = it->second;
    return ret;
}

int wrapSetCallbacks(const camera_module_callbacks_t* callbacks) {
    return gRealModule->set_callbacks(callbacks);
}

void wrapGetVendorTagOps(vendor_tag_ops_t* ops) {
    gRealModule->get_vendor_tag_ops(ops);
}

int wrapOpenLegacy(const hw_module_t* /* module */, const char* id, uint32_t halVersion,
                   hw_device_t** device) {
    return gRealModule->open_legacy(&gRealModule->common, id, halVersion, device);
}

int wrapSetTorchMode(const char* cameraId, bool enabled) {
    return gRealModule->set_torch_mode(cameraId, enabled);
}

int wrapInit() {
    return gRealModule->init();
}

int wrapGetPhysicalCameraInfo(int physicalCameraId, camera_metadata_t** staticMetadata) {
    return gRealModule->get_physical_camera_info(physicalCameraId, staticMetadata);
}

int wrapIsStreamCombinationSupported(int cameraId,
                                     const camera_stream_combination_t* streams) {
    return gRealModule->is_stream_combination_supported(cameraId, streams);
}

void wrapNotifyDeviceStateChange(uint64_t deviceState) {
    gRealModule->notify_device_state_change(deviceState);
}

hw_module_methods_t gModuleMethods = {
        .open = wrapOpen,
};

}  // namespace

extern "C" {

camera_module_t HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = CAMERA_HARDWARE_MODULE_ID,
                        .name = "Pixel C camera wrapper",
                        .author = "The LineageOS Project",
                        .methods = &gModuleMethods,
                        .dso = nullptr,
                        .reserved = {0},
                },
        .get_number_of_cameras = wrapGetNumberOfCameras,
        .get_camera_info = wrapGetCameraInfo,
        .set_callbacks = nullptr,
        .get_vendor_tag_ops = nullptr,
        .open_legacy = nullptr,
        .set_torch_mode = nullptr,
        .init = nullptr,
        .get_physical_camera_info = nullptr,
        .is_stream_combination_supported = nullptr,
        .notify_device_state_change = nullptr,
        .reserved = {nullptr},
};

}  // extern "C"

namespace {

// Load the real HAL as soon as this module is loaded: the camera provider
// reads the module version and optional methods before calling anything.
__attribute__((constructor)) void loadRealModule() {
    void* handle = dlopen(kRealModulePath, RTLD_NOW);
    if (handle == nullptr) {
        ALOGE("Failed to load %s: %s", kRealModulePath, dlerror());
        return;
    }

    hw_module_t* module = static_cast<hw_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));
    if (module == nullptr || strcmp(module->id, CAMERA_HARDWARE_MODULE_ID) != 0) {
        ALOGE("%s is not a camera HAL", kRealModulePath);
        dlclose(handle);
        return;
    }
    module->dso = handle;

    gRealModule = reinterpret_cast<camera_module_t*>(const_cast<hw_module_t*>(module));
    HAL_MODULE_INFO_SYM.common.module_api_version = module->module_api_version;

    if (gRealModule->set_callbacks) HAL_MODULE_INFO_SYM.set_callbacks = wrapSetCallbacks;
    if (gRealModule->get_vendor_tag_ops)
        HAL_MODULE_INFO_SYM.get_vendor_tag_ops = wrapGetVendorTagOps;
    if (gRealModule->open_legacy) HAL_MODULE_INFO_SYM.open_legacy = wrapOpenLegacy;
    if (gRealModule->set_torch_mode) HAL_MODULE_INFO_SYM.set_torch_mode = wrapSetTorchMode;
    if (gRealModule->init) HAL_MODULE_INFO_SYM.init = wrapInit;
    if (gRealModule->get_physical_camera_info)
        HAL_MODULE_INFO_SYM.get_physical_camera_info = wrapGetPhysicalCameraInfo;
    if (gRealModule->is_stream_combination_supported)
        HAL_MODULE_INFO_SYM.is_stream_combination_supported = wrapIsStreamCombinationSupported;
    if (gRealModule->notify_device_state_change)
        HAL_MODULE_INFO_SYM.notify_device_state_change = wrapNotifyDeviceStateChange;
}

}  // namespace
