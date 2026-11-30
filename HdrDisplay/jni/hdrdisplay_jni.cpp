/*
 * SPDX-FileCopyrightText: 2026 lunar-seal
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android_util_Binder.h>
#include <gui/SurfaceComposerClient.h>
#include <jni.h>
#include <ui/DisplayId.h>

using android::IBinder;
using android::PhysicalDisplayId;
using android::sp;
using android::SurfaceComposerClient;

// SurfaceFlinger token of a physical display, which SurfaceControlHdrLayerInfoListener
// needs. Apps have no Java API for it.
extern "C" JNIEXPORT jobject JNICALL
Java_org_lineageos_samsung_hdrdisplay_HdrDisplayController_nativeGetPhysicalDisplayToken(
        JNIEnv* env, jclass, jlong physicalDisplayId) {
    sp<IBinder> token = SurfaceComposerClient::getPhysicalDisplayToken(
            PhysicalDisplayId::fromValue(static_cast<uint64_t>(physicalDisplayId)));
    return android::javaObjectForIBinder(env, token);
}
