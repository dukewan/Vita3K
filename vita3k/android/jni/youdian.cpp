// 游典's additions to Vita3K's Android layer (github.com/dukewan/Vita3K, branch youdian; GPL-2.0-or-later
// as the rest): what its own PS Vita player sets while a game runs.
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#include "android_state.h"

#include <config/state.h>
#include <ctrl/state.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <renderer/state.h>
#include <touch/functions.h>
#include <touch/state.h>

#include <jni.h>

#include <mutex>
#include <vector>

extern "C" {

// The pad's buttons (15, by the console button each presses) and axes (6: LX LY RX RY L2 R2), taken at once.
JNIEXPORT jboolean JNICALL
Java_org_vita3k_emulator_NativeLib_youdianSetBinds(JNIEnv *env, jclass, jintArray buttons, jintArray axes) {
    auto *emuenv = get_emuenv();
    if (!emuenv || !buttons || !axes)
        return JNI_FALSE;
    if (env->GetArrayLength(buttons) != 15 || env->GetArrayLength(axes) != 6)
        return JNI_FALSE;

    jint b[15], a[6];
    env->GetIntArrayRegion(buttons, 0, 15, b);
    env->GetIntArrayRegion(axes, 0, 6, a);
    std::vector<short> binds(15), axis_binds(6);
    for (int i = 0; i < 15; i++)
        binds[i] = static_cast<short>(b[i] < 0 || b[i] > 14 ? i : b[i]);
    for (int i = 0; i < 6; i++)
        axis_binds[i] = static_cast<short>(a[i] < 0 || a[i] > 5 ? i : a[i]);

    std::lock_guard<std::mutex> guard(emuenv->ctrl.mutex);
    emuenv->cfg.controller_binds = binds;
    emuenv->cfg.controller_axis_binds = axis_binds;
    return JNI_TRUE;
}

// The fingers on the rear touch pad now (ids, then x and y in 0..1 as [x0, y0, x1, y1…]); none lifts them.
JNIEXPORT void JNICALL
Java_org_vita3k_emulator_NativeLib_youdianRearTouch(JNIEnv *env, jclass, jintArray ids, jfloatArray xy) {
    auto *emuenv = get_emuenv();
    if (!emuenv)
        return;
    const jsize count = ids ? env->GetArrayLength(ids) : 0;
    if (count <= 0 || !xy || env->GetArrayLength(xy) < count * 2) {
        youdian_set_rear_touch(emuenv->touch, 0, nullptr, nullptr, nullptr);
        return;
    }
    const jsize n = count > 6 ? 6 : count;
    jint id[6];
    jfloat pos[12];
    env->GetIntArrayRegion(ids, 0, n, id);
    env->GetFloatArrayRegion(xy, 0, n * 2, pos);
    int out_id[6];
    float xs[6], ys[6];
    for (jsize i = 0; i < n; i++) {
        out_id[i] = id[i];
        xs[i] = pos[i * 2];
        ys[i] = pos[i * 2 + 1];
    }
    youdian_set_rear_touch(emuenv->touch, n, out_id, xs, ys);
}

// The game's picture as the renderer has it now (its bytes R G B A, a row after a row), its width and
// height into size; null when there's none. For the menu's picture: the screen itself can't be copied
// under every driver (Turnip's buffers came out as noise).
JNIEXPORT jbyteArray JNICALL
Java_org_vita3k_emulator_NativeLib_youdianFrame(JNIEnv *env, jclass, jintArray size) {
    auto *emuenv = get_emuenv();
    if (!emuenv || !emuenv->renderer || !size || env->GetArrayLength(size) < 2)
        return nullptr;
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> frame = emuenv->renderer->dump_frame(emuenv->display, width, height);
    if (frame.empty() || width == 0 || height == 0 || frame.size() != static_cast<size_t>(width) * height)
        return nullptr;
    for (uint32_t &pixel : frame)
        pixel |= 0xFF000000;
    const jsize bytes = static_cast<jsize>(frame.size() * 4);
    jbyteArray out = env->NewByteArray(bytes);
    if (!out)
        return nullptr;
    env->SetByteArrayRegion(out, 0, bytes, reinterpret_cast<const jbyte *>(frame.data()));
    const jint wh[2] = { static_cast<jint>(width), static_cast<jint>(height) };
    env->SetIntArrayRegion(size, 0, 2, wh);
    return out;
}

} // extern "C"
