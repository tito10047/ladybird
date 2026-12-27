# Copyright (c) 2022, Andrew Kaster <akaster@serenityos.org>
#
# SPDX-License-Identifier: BSD-2-Clause
#

#
# Puts together what the Gradle build of UI/Android packages: the native libraries in android/jniLibs/<ABI>, which are
# those of the UI and the helpers with the Lagom libraries they load, and the browser's resources in
# android/assets/ladybird-resources.zip, which the application unpacks where the engine finds them.
#
set(ANDROID_PACKAGE_DIR "${CMAKE_BINARY_DIR}/android")
set(ANDROID_RESOURCES_DIR "${CMAKE_BINARY_DIR}/${IN_BUILD_PREFIX}${CMAKE_INSTALL_DATADIR}/Lagom")

# The C++ standard library of the NDK is shared, and the application ships it along with ours.
set(ANDROID_LIBCXX_SHARED "${CMAKE_ANDROID_NDK}/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/libc++_shared.so")
if (NOT EXISTS "${ANDROID_LIBCXX_SHARED}")
    file(GLOB_RECURSE ANDROID_LIBCXX_SHARED "${CMAKE_ANDROID_NDK}/toolchains/llvm/prebuilt/*/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so")
endif()

add_custom_target(android-package ALL
    COMMAND "${CMAKE_COMMAND}"
        "-DLIBRARY_DIRECTORY=${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
        "-DOUTPUT_DIRECTORY=${ANDROID_PACKAGE_DIR}/jniLibs/${ANDROID_ABI}"
        "-DEXTRA_LIBRARIES=${ANDROID_LIBCXX_SHARED}"
        -P "${CMAKE_CURRENT_LIST_DIR}/StageAndroidLibraries.cmake"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${ANDROID_PACKAGE_DIR}/assets"
    COMMAND "${CMAKE_COMMAND}" -E chdir "${ANDROID_RESOURCES_DIR}"
        "${CMAKE_COMMAND}" -E tar cf "${ANDROID_PACKAGE_DIR}/assets/ladybird-resources.zip" --format=zip .
    COMMENT "Staging the native libraries and resources for the Android application"
    VERBATIM
)
add_dependencies(android-package ladybird ${ladybird_helper_processes})
