/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <jni.h>

namespace Ladybird {

// Makes every helper that LibWebView spawns a service of the application, through the HelperLauncher of the Kotlin side.
// The helpers find the browser's files where an executable in binary_directory would.
void install_helper_launcher(JNIEnv*, jobject kotlin_launcher, ByteString binary_directory);

}
