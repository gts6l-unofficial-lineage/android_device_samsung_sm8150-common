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
// stock framework runs it on the mix of every speaker output and hands the HAL four channels
// for a stream that was opened as stereo; the HAL opens the speaker link with four channels
// once it is told so (l_effect_tdm_framework_enable) and keeps two for every other device.
//
// Here the mixers of the framework have four channels all the time (the audio policy lists
// AUDIO_CHANNEL_OUT_QUAD), the effect fills them, and this wrapper is what the stock framework
// is to the HAL: the stream is opened as stereo, gets the four channels while it is routed to
// the speakers and the front pair otherwise. The amplifiers stay on the slots of the stock
// mixer paths (0 to 3), the library places the channels by rotation itself.
constexpr char kSpeakerChannelsProperty[] = "ro.vendor.audio.soundbooster.channels";

// Outputs that are passed on as the framework opens them: the stock HAL has no four channels
// for these.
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
    std::vector<uint8_t> buffer;
    ssize_t (*write)(audio_stream_out*, const void*, size_t);
    size_t (*getBufferSize)(const audio_stream*);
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
int (*gStockOpenOutputStream)(audio_hw_device*, audio_io_handle_t, audio_devices_t,
                              audio_output_flags_t, audio_config*, audio_stream_out**,
                              const char*);
void (*gStockCloseOutputStream)(audio_hw_device*, audio_stream_out*);
int (*gStockCreateAudioPatch)(audio_hw_device*, unsigned int, const audio_port_config*,
                              unsigned int, const audio_port_config*, audio_patch_handle_t*);

bool gQuadSpeakers;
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

// Four channels to the front pair, with the back pair added for the rare track that has one.
template <typename T, typename Sum>
void foldToStereo(const void* in, void* out, size_t frames, Sum min, Sum max) {
    const auto src = static_cast<const T*>(in);
    const auto dst = static_cast<T*>(out);

    for (size_t i = 0; i < frames; i++) {
        for (size_t c = 0; c < 2; c++) {
            const Sum sum = static_cast<Sum>(src[4 * i + c]) + src[4 * i + 2 + c];
            dst[2 * i + c] = static_cast<T>(sum < min ? min : sum > max ? max : sum);
        }
    }
}

// Without the effect (it is not attached to this output, or it is switched off) the mixer
// leaves the back pair empty and two of the four speakers would stay silent. The effect leaves
// it empty too while the tablet is upright and one of left and right is silent; that sound then
// plays on all four speakers.
template <typename T>
bool backPairSilent(const void* in, size_t frames) {
    const auto src = static_cast<const T*>(in);

    for (size_t i = 0; i < frames; i++) {
        if (src[4 * i + 2] != 0 || src[4 * i + 3] != 0) {
            return false;
        }
    }

    return true;
}

template <typename T>
void copyFrontToBack(const void* in, void* out, size_t frames) {
    const auto src = static_cast<const T*>(in);
    const auto dst = static_cast<T*>(out);

    for (size_t i = 0; i < frames; i++) {
        dst[4 * i] = dst[4 * i + 2] = src[4 * i];
        dst[4 * i + 1] = dst[4 * i + 3] = src[4 * i + 1];
    }
}

ssize_t quadWrite(audio_stream_out* stream, const void* buffer, size_t bytes) {
    const auto quad = findQuadStream(&stream->common);

    if (quad == nullptr) {
        return -EINVAL;
    }

    std::lock_guard<std::mutex> lock(quad->lock);
    const bool wide = quad->format != AUDIO_FORMAT_PCM_16_BIT;
    const size_t frames = bytes / (wide ? 4 * sizeof(int32_t) : 4 * sizeof(int16_t));

    if (quad->buffer.size() < bytes) {
        quad->buffer.resize(bytes);
    }

    const bool speakers = onSpeakers(quad->devices);
    followRoute(quad.get(), stream, speakers);

    if (speakers) {
        if (wide ? backPairSilent<int32_t>(buffer, frames)
                 : backPairSilent<int16_t>(buffer, frames)) {
            if (wide) {
                copyFrontToBack<int32_t>(buffer, quad->buffer.data(), frames);
            } else {
                copyFrontToBack<int16_t>(buffer, quad->buffer.data(), frames);
            }
            buffer = quad->buffer.data();
        }
        return quad->write(stream, buffer, bytes);
    }

    switch (quad->format) {
        case AUDIO_FORMAT_PCM_16_BIT:
            foldToStereo<int16_t, int32_t>(buffer, quad->buffer.data(), frames, INT16_MIN,
                                           INT16_MAX);
            break;
        case AUDIO_FORMAT_PCM_8_24_BIT:
            foldToStereo<int32_t, int64_t>(buffer, quad->buffer.data(), frames, -(1 << 23),
                                           (1 << 23) - 1);
            break;
        case AUDIO_FORMAT_PCM_FLOAT:
            foldToStereo<float, float>(buffer, quad->buffer.data(), frames, -1.0f, 1.0f);
            break;
        default:
            foldToStereo<int32_t, int64_t>(buffer, quad->buffer.data(), frames, INT32_MIN,
                                           INT32_MAX);
            break;
    }

    const auto ret = quad->write(stream, quad->buffer.data(), bytes / 2);
    return ret > 0 ? ret * 2 : ret;
}

audio_channel_mask_t quadGetChannels(const audio_stream* /* stream */) {
    return AUDIO_CHANNEL_OUT_QUAD;
}

size_t quadGetBufferSize(const audio_stream* stream) {
    const auto quad = findQuadStream(stream);
    return quad == nullptr ? 0 : quad->getBufferSize(stream) * 2;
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
    if (config->channel_mask != AUDIO_CHANNEL_OUT_QUAD || (flags & kNoQuadFlags) != 0) {
        return gStockOpenOutputStream(dev, handle, devices, flags, config, streamOut, address);
    }

    config->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
    const auto ret = gStockOpenOutputStream(dev, handle, devices, flags, config, streamOut, address);
    config->channel_mask = AUDIO_CHANNEL_OUT_QUAD;

    if (ret != 0) {
        return ret;
    }

    const auto stream = *streamOut;
    const auto quad = std::make_shared<QuadStream>();
    quad->handle = handle;
    quad->devices = devices;
    quad->format = stream->common.get_format(&stream->common);
    quad->write = stream->write;
    quad->getBufferSize = stream->common.get_buffer_size;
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
    stream->common.get_channels = quadGetChannels;
    stream->common.get_buffer_size = quadGetBufferSize;
    stream->common.set_parameters = quadSetParameters;
    if (stream->get_presentation_position != nullptr) {
        stream->get_presentation_position = quadGetPresentationPosition;
    }
    if (stream->get_render_position != nullptr) {
        stream->get_render_position = quadGetRenderPosition;
    }

    ALOGI("Output %d (flags %#x, format %#x) has four channels for the speakers", handle, flags,
          quad->format);
    return 0;
}

void adevCloseOutputStream(audio_hw_device* dev, audio_stream_out* stream) {
    {
        std::lock_guard<std::mutex> lock(gQuadLock);
        gQuadStreams.erase(&stream->common);
    }

    gStockCloseOutputStream(dev, stream);
}

int adevSetParameters(audio_hw_device* dev, const char* kvpairs) {
    const auto parms = str_parms_create_str(kvpairs);

    if (parms == nullptr) {
        return gStockSetParameters(dev, kvpairs);
    }

    std::string params = kvpairs;
    char value[32];

    if (str_parms_get_str(parms, "rotation", value, sizeof(value)) >= 0) {
        if (gQuadSpeakers) {
            // The effect places the channels, the amplifiers keep their slots.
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

            gQuadSpeakers = property_get_int32(kSpeakerChannelsProperty, 2) == 4;

            if (gQuadSpeakers) {
                gStockOpenOutputStream = adev->open_output_stream;
                adev->open_output_stream = adevOpenOutputStream;
                gStockCloseOutputStream = adev->close_output_stream;
                adev->close_output_stream = adevCloseOutputStream;
                if (adev->create_audio_patch != nullptr) {
                    gStockCreateAudioPatch = adev->create_audio_patch;
                    adev->create_audio_patch = adevCreateAudioPatch;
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
