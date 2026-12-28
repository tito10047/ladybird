/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <jni.h>

namespace Ladybird {

JavaVM* java_vm();
void set_java_vm(JavaVM*);

// Android connects the standard output and error of an application to /dev/null. The engine's Rust code (ak::warnln)
// and third-party libraries write their messages there, so this sends each line of the two to logcat instead. Once per
// process; later calls do nothing.
void forward_standard_streams_to_log();

// Sends what is left of the standard streams to logcat, and stops forwarding them. For a process that is about to end.
void finish_forwarding_standard_streams();

// Gives the current thread a JNIEnv for as long as the object lives, attaching the thread to the Java VM if it was not.
class JavaEnvironment {
public:
    JavaEnvironment();
    ~JavaEnvironment();

    JavaEnvironment(JavaEnvironment const&) = delete;
    JavaEnvironment& operator=(JavaEnvironment const&) = delete;

    JNIEnv* get() const { return m_env; }
    JNIEnv* operator->() const { return m_env; }

    // A local reference to a new Java string, or null if the VM is out of memory.
    jstring jstring_from_ak_string(StringView) const;
    jstring jstring_from_utf16(Utf16View const&) const;

    // Clears an exception that a call into Java left, logging it, and returns whether there was one.
    bool clear_pending_exception(StringView what) const;

private:
    JNIEnv* m_env { nullptr };
    bool m_did_attach_thread { false };
};

// Java strings are UTF-16. Reading them as such keeps characters outside the BMP intact, which the "modified UTF-8"
// of GetStringUTFChars() does not.
Optional<String> string_from_jstring(JNIEnv*, jstring);
Optional<Utf16String> utf16_string_from_jstring(JNIEnv*, jstring);
Optional<ByteString> byte_string_from_jstring(JNIEnv*, jstring);
Optional<Vector<ByteString>> byte_strings_from_jarray(JNIEnv*, jobjectArray);

}
