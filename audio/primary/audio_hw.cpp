/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-FileCopyrightText: 2026 lunar-seal
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "audio_hw_sm8150"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <mutex>
#include <string>

#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <tinyalsa/asoundlib.h>

namespace {

constexpr char kStockLibPath[] = "/vendor/lib/hw/audio.primary.msmnile.so";

// Devices with four speaker amplifiers get stereo on the speaker TDM link: each amplifier
// takes the left (slot 0) or the right (slot 1) channel, depending on the display rotation.
constexpr const char* kSlotControls[] = {
        "FL ASPRX1 Slot Position",
        "FR ASPRX1 Slot Position",
        "RL ASPRX1 Slot Position",
        "RR ASPRX1 Slot Position",
};

constexpr int kSlotPositions0[] = {0, 1, 0, 1};
constexpr int kSlotPositions90[] = {1, 1, 0, 0};
constexpr int kSlotPositions180[] = {1, 0, 1, 0};
constexpr int kSlotPositions270[] = {0, 0, 1, 1};

std::mutex gHookLock;

hw_module_t* gStockModule;
int (*gStockSetParameters)(audio_hw_device*, const char*);

void setSlotPositions(const int* values) {
    const auto mixer = mixer_open(0);

    if (mixer == nullptr) {
        ALOGE("Failed to open mixer");
        return;
    }

    for (size_t i = 0; i < 4; i++) {
        const auto ctl = mixer_get_ctl_by_name(mixer, kSlotControls[i]);

        if (ctl == nullptr) {
            // Not a device with four amplifiers.
            break;
        }

        if (mixer_ctl_set_value(ctl, 0, values[i]) < 0) {
            ALOGE("Failed to set ctl value %d for %s", values[i], kSlotControls[i]);
        }
    }

    mixer_close(mixer);
}

int adevSetParameters(audio_hw_device* dev, const char* kvpairs) {
    const auto parms = str_parms_create_str(kvpairs);

    if (parms == nullptr) {
        return gStockSetParameters(dev, kvpairs);
    }

    std::string params = kvpairs;
    char value[32];

    if (str_parms_get_str(parms, "rotation", value, sizeof(value)) >= 0) {
        if (!strcmp(value, "0")) {
            setSlotPositions(kSlotPositions0);
        } else if (!strcmp(value, "90")) {
            setSlotPositions(kSlotPositions90);
        } else if (!strcmp(value, "180")) {
            setSlotPositions(kSlotPositions180);
        } else if (!strcmp(value, "270")) {
            setSlotPositions(kSlotPositions270);
        }

        // Rotation is handled entirely here, don't forward it to the stock HAL.
        str_parms_del(parms, "rotation");
        const auto str = str_parms_to_str(parms);
        params = str;
        free(str);
    }

    // Samsung sets the g_sco_samplerate audio parameter in the framework.
    if (str_parms_get_str(parms, "bt_wbs", value, sizeof(value)) >= 0) {
        params += ";g_sco_samplerate=";
        params += !strcmp(value, "on") ? "16000" : "8000";
    }

    str_parms_destroy(parms);

    return gStockSetParameters(dev, params.c_str());
}

int adevOpen(const hw_module_t* /* module */, const char* name, hw_device_t** device) {
    if (gStockModule == nullptr) {
        const auto handle = dlopen(kStockLibPath, RTLD_NOW);

        if (handle == nullptr) {
            ALOGE("Failed to dlopen %s: %s", kStockLibPath, dlerror());
            return -EINVAL;
        }

        gStockModule = static_cast<hw_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));

        if (gStockModule == nullptr) {
            ALOGE("Failed to find %s in %s", HAL_MODULE_INFO_SYM_AS_STR, kStockLibPath);
            dlclose(handle);
            return -EINVAL;
        }

        gStockModule->dso = handle;
    }

    const auto ret = gStockModule->methods->open(gStockModule, name, device);

    if (ret != 0) {
        return ret;
    }

    // The stock HAL casts the device back to its private struct in every callback,
    // so hook the function pointers in place rather than wrapping the device.
    const auto adev = reinterpret_cast<audio_hw_device*>(*device);

    {
        std::lock_guard<std::mutex> lock(gHookLock);
        if (adev->set_parameters != adevSetParameters) {
            gStockSetParameters = adev->set_parameters;
            adev->set_parameters = adevSetParameters;

            // The stock mixer paths spread the amplifiers over four slots.
            // Start in portrait until the framework reports the rotation.
            setSlotPositions(kSlotPositions0);
        }
    }

    return 0;
}

hw_module_methods_t gModuleMethods = {
        .open = adevOpen,
};

}  // namespace

audio_module HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = AUDIO_HARDWARE_MODULE_ID,
                        .name = "sm8150 audio HAL wrapper",
                        .author = "The LineageOS Project",
                        .methods = &gModuleMethods,
                },
};
