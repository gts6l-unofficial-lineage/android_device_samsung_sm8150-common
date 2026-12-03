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

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <cutils/properties.h>
#include <cutils/str_parms.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <system/audio.h>
#include <audio_utils/primitives.h>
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

// Set to 4 on devices whose Sound Booster library drives the four speakers one by one. The
// stock framework mixes stereo, runs the library behind the mix of every speaker output (an
// endpoint, not an effect of the output) and hands the HAL its four channels for a stream that
// was opened as stereo; the HAL opens the speaker link with four channels once it is told so
// (l_effect_tdm_framework_enable) and keeps two for every other device.
//
// This wrapper is that endpoint: the mixers of the framework have two channels, so multichannel
// tracks are downmixed as usual, and while a stream is routed to the speakers the wrapper turns
// its stereo into the four channels with the library (through the effect library of Sound
// Booster, which the effect that SoundBoosterStage attaches controls), or, while that effect is
// off, by giving each speaker the left or the right channel by rotation. The amplifiers stay on
// the slots of the stock mixer paths (0 to 3).
//
// As in the stock framework, the library runs the engine that belongs to the flags of the
// output, and is told the audio mode: its engine of the primary output stops during a VoIP call.
constexpr char kSpeakerChannelsProperty[] = "ro.vendor.audio.soundbooster.channels";

// The effect library, loaded by the effect HAL in this process too; see SoundBoosterEffect.cpp
// in hardware/samsung for the endpoint functions.
constexpr char kSoundBoosterLibPath[] = "/vendor/lib/soundfx/libsamsungSoundbooster_plus.so";

struct SoundBoosterEndpoint;
SoundBoosterEndpoint* (*gEndpointCreate)(uint32_t sampleRate, audio_output_flags_t flags);
void (*gEndpointRelease)(SoundBoosterEndpoint* endpoint);
int (*gEndpointProcess)(SoundBoosterEndpoint* endpoint, float* out, float* in, size_t frames,
                        bool speaker);
void (*gEndpointSetAudioMode)(audio_mode_t mode);

// Frames converted to float at a time.
constexpr size_t kEndpointFrames = 1024;

// The mixer outputs, which the stock HAL gives four channels on the speakers.
constexpr audio_output_flags_t kQuadFlags = static_cast<audio_output_flags_t>(
        AUDIO_OUTPUT_FLAG_PRIMARY | AUDIO_OUTPUT_FLAG_DEEP_BUFFER | AUDIO_OUTPUT_FLAG_FAST);
constexpr audio_output_flags_t kNoQuadFlags = static_cast<audio_output_flags_t>(
        AUDIO_OUTPUT_FLAG_DIRECT | AUDIO_OUTPUT_FLAG_COMPRESS_OFFLOAD |
        AUDIO_OUTPUT_FLAG_MMAP_NOIRQ | AUDIO_OUTPUT_FLAG_INCALL_MUSIC);

struct QuadStream {
    // Held while the stock HAL writes or changes the route, so that the channels of a buffer
    // always match the device the HAL has opened.
    std::mutex lock;
    audio_io_handle_t handle;
    audio_devices_t devices;
    audio_format_t format;
    SoundBoosterEndpoint* endpoint;
    std::vector<uint8_t> buffer;
    std::vector<float> stereo;
    std::vector<float> quad;
    ssize_t (*write)(audio_stream_out*, const void*, size_t);
    int (*setParameters)(audio_stream*, const char*);
    int (*getPresentationPosition)(const audio_stream_out*, uint64_t*, struct timespec*);
    int (*getRenderPosition)(const audio_stream_out*, uint32_t*);

    // The stock HAL counts the frames of the stream as it opened it. On the speakers it gets
    // four channels and its position runs at half the rate; Samsung's framework makes up for
    // that, so this wrapper does too. Positions are kept continuous across route changes.
    std::mutex positionLock;
    bool positionOnSpeakers;
    uint64_t positionBase;
    uint64_t halPositionBase;

    ~QuadStream() {
        if (endpoint != nullptr) {
            gEndpointRelease(endpoint);
        }
    }
};

// Frames the HAL counts per frame of the framework: it was opened for stereo, so a buffer of
// four channels counts as twice as many frames.
uint64_t positionScale(bool speakers) {
    return speakers ? audio_channel_count_from_out_mask(AUDIO_CHANNEL_OUT_QUAD) /
                              audio_channel_count_from_out_mask(AUDIO_CHANNEL_OUT_STEREO)
                    : 1;
}

// Called with positionLock held.
uint64_t scaledPosition(QuadStream* quad, uint64_t halFrames) {
    if (halFrames < quad->halPositionBase) {
        // The HAL started counting again.
        quad->positionBase = 0;
        quad->halPositionBase = 0;
    }
    return quad->positionBase +
           (halFrames - quad->halPositionBase) * positionScale(quad->positionOnSpeakers);
}

// Called with the stream lock held, before the first write on a new route.
void followRoute(QuadStream* quad, audio_stream_out* stream, bool speakers) {
    std::lock_guard<std::mutex> lock(quad->positionLock);

    if (speakers == quad->positionOnSpeakers) {
        return;
    }

    uint64_t frames;
    struct timespec timestamp;
    if (quad->getPresentationPosition != nullptr &&
        quad->getPresentationPosition(stream, &frames, &timestamp) == 0) {
        quad->positionBase = scaledPosition(quad, frames);
        quad->halPositionBase = frames;
    }
    quad->positionOnSpeakers = speakers;
}

std::mutex gHookLock;

hw_module_t* gStockModule;
int (*gStockSetParameters)(audio_hw_device*, const char*);
int (*gStockSetMode)(audio_hw_device*, audio_mode_t);
int (*gStockOpenOutputStream)(audio_hw_device*, audio_io_handle_t, audio_devices_t,
                              audio_output_flags_t, audio_config*, audio_stream_out**,
                              const char*);
void (*gStockCloseOutputStream)(audio_hw_device*, audio_stream_out*);
int (*gStockCreateAudioPatch)(audio_hw_device*, unsigned int, const audio_port_config*,
                              unsigned int, const audio_port_config*, audio_patch_handle_t*);

bool gQuadSpeakers;
// Without the library: the channel (0 left, 1 right) of each speaker by rotation.
std::atomic<const int*> gQuadSlots = kSlotPositions0;
std::mutex gQuadLock;
std::map<const audio_stream*, std::shared_ptr<QuadStream>> gQuadStreams;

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

std::shared_ptr<QuadStream> findQuadStream(const audio_stream* stream) {
    std::lock_guard<std::mutex> lock(gQuadLock);
    const auto it = gQuadStreams.find(stream);
    return it == gQuadStreams.end() ? nullptr : it->second;
}

bool onSpeakers(audio_devices_t devices) {
    // The test of the stock HAL (sec_get_output_channel_type).
    const auto mask = static_cast<uint32_t>(devices);
    return (mask & AUDIO_DEVICE_BIT_IN) == 0 && (mask & AUDIO_DEVICE_OUT_SPEAKER) != 0;
}

// Stereo to one channel per speaker, by rotation.
template <typename T>
void expandBySlots(const void* in, void* out, size_t frames, const int* slots) {
    const auto src = static_cast<const T*>(in);
    const auto dst = static_cast<T*>(out);

    for (size_t i = 0; i < frames; i++) {
        for (size_t c = 0; c < 4; c++) {
            dst[4 * i + c] = src[2 * i + slots[c]];
        }
    }
}

// Stereo to four channels with the library. Returns false while it does not run.
bool expandByEndpoint(QuadStream* quad, const void* in, void* out, size_t frames, bool speaker) {
    if (quad->endpoint == nullptr) {
        return false;
    }

    for (size_t done = 0; done < frames;) {
        const size_t n = std::min(frames - done, kEndpointFrames);
        float* stereo = quad->stereo.data();
        float* four = quad->quad.data();

        switch (quad->format) {
            case AUDIO_FORMAT_PCM_16_BIT:
                memcpy_to_float_from_i16(stereo, static_cast<const int16_t*>(in) + 2 * done,
                                         2 * n);
                break;
            case AUDIO_FORMAT_PCM_8_24_BIT:
                memcpy_to_float_from_q8_23(stereo, static_cast<const int32_t*>(in) + 2 * done,
                                           2 * n);
                break;
            default:
                memcpy(stereo, static_cast<const float*>(in) + 2 * done, 2 * n * sizeof(float));
                break;
        }

        if (gEndpointProcess(quad->endpoint, four, stereo, n, speaker) != 0) {
            // Off: the whole buffer goes the other way, the library has not seen any of it.
            return false;
        }

        switch (quad->format) {
            case AUDIO_FORMAT_PCM_16_BIT:
                memcpy_to_i16_from_float(static_cast<int16_t*>(out) + 4 * done, four, 4 * n);
                break;
            case AUDIO_FORMAT_PCM_8_24_BIT:
                memcpy_to_q8_23_from_float_with_clamp(static_cast<int32_t*>(out) + 4 * done,
                                                      four, 4 * n);
                break;
            default:
                memcpy(static_cast<float*>(out) + 4 * done, four, 4 * n * sizeof(float));
                break;
        }
        done += n;
    }

    return true;
}

ssize_t quadWrite(audio_stream_out* stream, const void* buffer, size_t bytes) {
    const auto quad = findQuadStream(&stream->common);

    if (quad == nullptr) {
        return -EINVAL;
    }

    std::lock_guard<std::mutex> lock(quad->lock);
    const bool speakers = onSpeakers(quad->devices);
    followRoute(quad.get(), stream, speakers);

    if (!speakers) {
        return quad->write(stream, buffer, bytes);
    }

    const bool narrow = quad->format == AUDIO_FORMAT_PCM_16_BIT;
    const size_t frames = bytes / (narrow ? 2 * sizeof(int16_t) : 2 * sizeof(int32_t));

    if (quad->buffer.size() < 2 * bytes) {
        quad->buffer.resize(2 * bytes);
    }

    if (!expandByEndpoint(quad.get(), buffer, quad->buffer.data(), frames,
                          quad->devices == AUDIO_DEVICE_OUT_SPEAKER)) {
        const int* slots = gQuadSlots.load();
        if (narrow) {
            expandBySlots<int16_t>(buffer, quad->buffer.data(), frames, slots);
        } else {
            expandBySlots<int32_t>(buffer, quad->buffer.data(), frames, slots);
        }
    }

    const auto ret = quad->write(stream, quad->buffer.data(), 2 * bytes);
    return ret > 0 ? ret / 2 : ret;
}

int quadGetPresentationPosition(const audio_stream_out* stream, uint64_t* frames,
                                struct timespec* timestamp) {
    const auto quad = findQuadStream(&stream->common);

    if (quad == nullptr || quad->getPresentationPosition == nullptr) {
        return -ENOSYS;
    }

    uint64_t halFrames;
    const auto ret = quad->getPresentationPosition(stream, &halFrames, timestamp);

    if (ret == 0) {
        std::lock_guard<std::mutex> lock(quad->positionLock);
        *frames = scaledPosition(quad.get(), halFrames);
    }
    return ret;
}

int quadGetRenderPosition(const audio_stream_out* stream, uint32_t* dspFrames) {
    const auto quad = findQuadStream(&stream->common);

    if (quad == nullptr || quad->getRenderPosition == nullptr) {
        return -ENOSYS;
    }

    uint32_t halFrames;
    const auto ret = quad->getRenderPosition(stream, &halFrames);

    if (ret == 0) {
        // Counted from the last standby, so no base: scaled by the current route only.
        std::lock_guard<std::mutex> lock(quad->positionLock);
        *dspFrames = static_cast<uint32_t>(halFrames * positionScale(quad->positionOnSpeakers));
    }
    return ret;
}

int quadSetParameters(audio_stream* stream, const char* kvpairs) {
    const auto quad = findQuadStream(stream);

    if (quad == nullptr) {
        return -EINVAL;
    }

    int devices = 0;
    const auto parms = str_parms_create_str(kvpairs);

    if (parms != nullptr) {
        if (str_parms_get_int(parms, AUDIO_PARAMETER_STREAM_ROUTING, &devices) < 0) {
            devices = 0;
        }
        str_parms_destroy(parms);
    }

    if (devices == 0) {
        return quad->setParameters(stream, kvpairs);
    }

    std::lock_guard<std::mutex> lock(quad->lock);
    const auto ret = quad->setParameters(stream, kvpairs);
    quad->devices = static_cast<audio_devices_t>(devices);
    return ret;
}

int adevCreateAudioPatch(audio_hw_device* dev, unsigned int numSources,
                         const audio_port_config* sources, unsigned int numSinks,
                         const audio_port_config* sinks, audio_patch_handle_t* handle) {
    std::shared_ptr<QuadStream> quad;
    uint32_t devices = 0;

    if (numSources == 1 && sources[0].type == AUDIO_PORT_TYPE_MIX) {
        std::lock_guard<std::mutex> lock(gQuadLock);
        for (const auto& [stream, candidate] : gQuadStreams) {
            if (candidate->handle == sources[0].ext.mix.handle) {
                quad = candidate;
                break;
            }
        }
    }

    for (unsigned int i = 0; i < numSinks; i++) {
        if (sinks[i].type == AUDIO_PORT_TYPE_DEVICE) {
            devices |= sinks[i].ext.device.type;
        }
    }

    if (quad == nullptr || devices == 0) {
        return gStockCreateAudioPatch(dev, numSources, sources, numSinks, sinks, handle);
    }

    std::lock_guard<std::mutex> lock(quad->lock);
    const auto ret = gStockCreateAudioPatch(dev, numSources, sources, numSinks, sinks, handle);
    if (ret == 0) {
        quad->devices = static_cast<audio_devices_t>(devices);
    }
    return ret;
}

int adevOpenOutputStream(audio_hw_device* dev, audio_io_handle_t handle, audio_devices_t devices,
                         audio_output_flags_t flags, audio_config* config,
                         audio_stream_out** streamOut, const char* address) {
    const auto ret = gStockOpenOutputStream(dev, handle, devices, flags, config, streamOut, address);

    if (ret != 0 || (flags & kQuadFlags) == 0 || (flags & kNoQuadFlags) != 0) {
        return ret;
    }

    const auto stream = *streamOut;
    const auto format = stream->common.get_format(&stream->common);

    if (stream->common.get_channels(&stream->common) != AUDIO_CHANNEL_OUT_STEREO ||
        (format != AUDIO_FORMAT_PCM_16_BIT && format != AUDIO_FORMAT_PCM_8_24_BIT &&
         format != AUDIO_FORMAT_PCM_FLOAT)) {
        ALOGW("Output %d (flags %#x, format %#x) is not stereo PCM: two channels only", handle,
              flags, format);
        return ret;
    }

    const auto quad = std::make_shared<QuadStream>();
    quad->handle = handle;
    quad->devices = devices;
    quad->format = format;
    quad->endpoint = gEndpointCreate != nullptr
                             ? gEndpointCreate(stream->common.get_sample_rate(&stream->common),
                                               flags)
                             : nullptr;
    quad->stereo.resize(2 * kEndpointFrames);
    quad->quad.resize(4 * kEndpointFrames);
    quad->write = stream->write;
    quad->setParameters = stream->common.set_parameters;
    quad->getPresentationPosition = stream->get_presentation_position;
    quad->getRenderPosition = stream->get_render_position;
    quad->positionOnSpeakers = onSpeakers(devices);
    quad->positionBase = 0;
    quad->halPositionBase = 0;

    {
        std::lock_guard<std::mutex> lock(gQuadLock);
        gQuadStreams[&stream->common] = quad;
    }

    stream->write = quadWrite;
    stream->common.set_parameters = quadSetParameters;
    if (stream->get_presentation_position != nullptr) {
        stream->get_presentation_position = quadGetPresentationPosition;
    }
    if (stream->get_render_position != nullptr) {
        stream->get_render_position = quadGetRenderPosition;
    }

    ALOGI("Output %d (flags %#x, format %#x) has four channels for the speakers, %s", handle,
          flags, quad->format,
          quad->endpoint != nullptr ? "with Sound Booster" : "without Sound Booster");
    return 0;
}

void adevCloseOutputStream(audio_hw_device* dev, audio_stream_out* stream) {
    {
        std::lock_guard<std::mutex> lock(gQuadLock);
        gQuadStreams.erase(&stream->common);
    }

    gStockCloseOutputStream(dev, stream);
}

int adevSetMode(audio_hw_device* dev, audio_mode_t mode) {
    gEndpointSetAudioMode(mode);
    return gStockSetMode(dev, mode);
}

int adevSetParameters(audio_hw_device* dev, const char* kvpairs) {
    const auto parms = str_parms_create_str(kvpairs);

    if (parms == nullptr) {
        return gStockSetParameters(dev, kvpairs);
    }

    std::string params = kvpairs;
    char value[32];

    if (str_parms_get_str(parms, "rotation", value, sizeof(value)) >= 0) {
        const char* displayRotation = nullptr;

        if (gQuadSpeakers) {
            // The amplifiers keep their slots: Sound Booster places the channels, or the
            // wrapper while it is off.
            if (!strcmp(value, "0")) {
                gQuadSlots = kSlotPositions0;
                displayRotation = "0";
            } else if (!strcmp(value, "90")) {
                gQuadSlots = kSlotPositions90;
                displayRotation = "1";
            } else if (!strcmp(value, "180")) {
                gQuadSlots = kSlotPositions180;
                displayRotation = "2";
            } else if (!strcmp(value, "270")) {
                gQuadSlots = kSlotPositions270;
                displayRotation = "3";
            }
        } else if (!strcmp(value, "0")) {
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

        // Except for the Sound Booster of the DSP, which the stock HAL runs on a compress
        // offload stream on the speakers: Samsung's framework reports the display rotation
        // (Surface.ROTATION_*) for it.
        if (displayRotation != nullptr) {
            if (!params.empty()) {
                params += ";";
            }
            params += "g_hw_display_rotation=";
            params += displayRotation;
        }
    }

    // Samsung sets the g_sco_samplerate audio parameter in the framework.
    if (str_parms_get_str(parms, "bt_wbs", value, sizeof(value)) >= 0) {
        params += ";g_sco_samplerate=";
        params += !strcmp(value, "on") ? "16000" : "8000";
    }

    str_parms_destroy(parms);

    return gStockSetParameters(dev, params.c_str());
}

void loadSoundBooster() {
    // Kept loaded: the effect HAL holds the same library.
    const auto handle = dlopen(kSoundBoosterLibPath, RTLD_NOW);

    if (handle == nullptr) {
        ALOGW("Sound Booster not available: %s", dlerror());
        return;
    }

    gEndpointCreate = reinterpret_cast<decltype(gEndpointCreate)>(
            dlsym(handle, "SoundBooster_endpointCreate"));
    gEndpointRelease = reinterpret_cast<decltype(gEndpointRelease)>(
            dlsym(handle, "SoundBooster_endpointRelease"));
    gEndpointProcess = reinterpret_cast<decltype(gEndpointProcess)>(
            dlsym(handle, "SoundBooster_endpointProcess"));

    gEndpointSetAudioMode = reinterpret_cast<decltype(gEndpointSetAudioMode)>(
            dlsym(handle, "SoundBooster_endpointSetAudioMode"));

    if (gEndpointCreate == nullptr || gEndpointRelease == nullptr ||
        gEndpointProcess == nullptr || gEndpointSetAudioMode == nullptr) {
        ALOGW("%s has no endpoints", kSoundBoosterLibPath);
        gEndpointCreate = nullptr;
    }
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

            gQuadSpeakers = property_get_int32(kSpeakerChannelsProperty, 2) == 4;

            if (gQuadSpeakers) {
                loadSoundBooster();
                gStockOpenOutputStream = adev->open_output_stream;
                adev->open_output_stream = adevOpenOutputStream;
                gStockCloseOutputStream = adev->close_output_stream;
                adev->close_output_stream = adevCloseOutputStream;
                if (adev->create_audio_patch != nullptr) {
                    gStockCreateAudioPatch = adev->create_audio_patch;
                    adev->create_audio_patch = adevCreateAudioPatch;
                }
                if (gEndpointCreate != nullptr) {
                    gStockSetMode = adev->set_mode;
                    adev->set_mode = adevSetMode;
                }

                // What the stock framework sends once its effect for the four speakers is
                // there. The stock mixer paths have the amplifiers on slots 0 to 3 already.
                gStockSetParameters(adev, "l_effect_tdm_framework_enable=true");
            } else {
                // The stock mixer paths spread the amplifiers over four slots.
                // Start in portrait until the framework reports the rotation.
                setSlotPositions(kSlotPositions0);
            }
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
