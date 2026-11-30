/*
 * SPDX-FileCopyrightText: 2026 lunar-seal
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.samsung.hdrdisplay;

import android.app.Application;

public class HdrDisplayApp extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        new HdrDisplayController(this).start();
    }
}
