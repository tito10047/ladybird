/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "JNIHelpers.h"
#include <AK/Atomic.h>
#include <AK/Format.h>
#include <AK/Utf16View.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace Ladybird {

static Atomic<JavaVM*> s_java_vm { nullptr };

JavaVM* java_vm()
{
    auto* vm = s_java_vm.load();
    VERIFY(vm);
    return vm;
}

void set_java_vm(JavaVM* vm)
{
    s_java_vm.store(vm);
}

static constexpr char const* standard_stream_log_tag = "Ladybird";

static void* forward_lines_to_log(void* argument)
{
    auto fd = static_cast<int>(reinterpret_cast<intptr_t>(argument));
    // A longer line goes to logcat in pieces, which keeps each under the limit of a log entry (about 4 KiB).
    char buffer[2048];
    size_t used = 0;
    for (;;) {
        auto count = read(fd, buffer + used, sizeof(buffer) - 1 - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        used += static_cast<size_t>(count);

        size_t line_start = 0;
        for (size_t i = 0; i < used; ++i) {
            if (buffer[i] != '\n')
                continue;
            buffer[i] = '\0';
            if (i > line_start)
                __android_log_write(ANDROID_LOG_WARN, standard_stream_log_tag, buffer + line_start);
            line_start = i + 1;
        }
        if (line_start == 0 && used == sizeof(buffer) - 1) {
            buffer[used] = '\0';
            __android_log_write(ANDROID_LOG_WARN, standard_stream_log_tag, buffer);
            used = 0;
        } else {
            memmove(buffer, buffer + line_start, used - line_start);
            used -= line_start;
        }
    }
    close(fd);
    return nullptr;
}

static Atomic<bool> s_is_forwarding { false };
static pthread_t s_forwarding_thread {};
static Atomic<bool> s_has_forwarding_thread { false };

void forward_standard_streams_to_log()
{
    if (s_is_forwarding.exchange(true))
        return;

    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC) < 0) {
        warnln("Ladybird: Could not forward the standard streams to the log: {}", strerror(errno));
        return;
    }
    auto [read_fd, write_fd] = pipe_fds;

    // NB: The reader starts first: a write to a pipe that nobody reads would block once the pipe is full.
    pthread_t thread;
    if (auto result = pthread_create(&thread, nullptr, forward_lines_to_log, reinterpret_cast<void*>(static_cast<intptr_t>(read_fd))); result != 0) {
        warnln("Ladybird: Could not forward the standard streams to the log: {}", strerror(result));
        close(read_fd);
        close(write_fd);
        return;
    }
    pthread_setname_np(thread, "LadybirdStdio");

    // The lines of the C library's stdout go out as they are written, not when its buffer is full.
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (dup2(write_fd, STDOUT_FILENO) < 0 || dup2(write_fd, STDERR_FILENO) < 0)
        warnln("Ladybird: Could not forward the standard streams to the log: {}", strerror(errno));
    close(write_fd);
    s_forwarding_thread = thread;
    s_has_forwarding_thread.store(true);
}

void finish_forwarding_standard_streams()
{
    if (!s_has_forwarding_thread.exchange(false))
        return;
    fflush(stdout);
    fflush(stderr);
    // The standard streams hold the only write ends of the pipe. Once they are gone, the thread reads to the end of what
    // was written and stops.
    auto null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null_fd < 0)
        return;
    dup2(null_fd, STDOUT_FILENO);
    dup2(null_fd, STDERR_FILENO);
    close(null_fd);
    pthread_join(s_forwarding_thread, nullptr);
}

JavaEnvironment::JavaEnvironment()
{
    auto* vm = java_vm();
    auto result = vm->GetEnv(reinterpret_cast<void**>(&m_env), JNI_VERSION_1_6);
    if (result == JNI_EDETACHED) {
        result = vm->AttachCurrentThread(&m_env, nullptr);
        VERIFY(result == JNI_OK);
        m_did_attach_thread = true;
    } else {
        VERIFY(result == JNI_OK);
    }
    VERIFY(m_env);
}

JavaEnvironment::~JavaEnvironment()
{
    if (m_did_attach_thread)
        java_vm()->DetachCurrentThread();
}

jstring JavaEnvironment::jstring_from_ak_string(StringView string) const
{
    auto utf16 = Utf16String::from_utf8_with_replacement_character(string);
    return jstring_from_utf16(utf16.utf16_view());
}

jstring JavaEnvironment::jstring_from_utf16(Utf16View const& view) const
{
    if (view.has_latin1_storage()) {
        Vector<jchar> code_units;
        code_units.ensure_capacity(view.length_in_code_units());
        for (size_t i = 0; i < view.length_in_code_units(); ++i)
            code_units.unchecked_append(view.code_unit_at(i));
        return m_env->NewString(code_units.data(), static_cast<jsize>(code_units.size()));
    }
    return m_env->NewString(reinterpret_cast<jchar const*>(view.utf16_span().data()), static_cast<jsize>(view.length_in_code_units()));
}

bool JavaEnvironment::clear_pending_exception(StringView what) const
{
    if (!m_env->ExceptionCheck())
        return false;
    warnln("Ladybird: A call into Java for {} threw", what);
    m_env->ExceptionDescribe();
    m_env->ExceptionClear();
    return true;
}

Optional<String> string_from_jstring(JNIEnv* env, jstring string)
{
    if (!string)
        return {};
    auto length = env->GetStringLength(string);
    auto const* characters = env->GetStringChars(string, nullptr);
    if (!characters)
        return {};
    Utf16View view { reinterpret_cast<char16_t const*>(characters), static_cast<size_t>(length) };
    auto result = view.to_utf8(AllowLonelySurrogates::No);
    env->ReleaseStringChars(string, characters);
    if (result.is_error())
        return {};
    return result.release_value();
}

// The text of an input method may hold a lone surrogate while it composes, which the page gets as it is.
Optional<Utf16String> utf16_string_from_jstring(JNIEnv* env, jstring string)
{
    if (!string)
        return {};
    auto length = env->GetStringLength(string);
    auto const* characters = env->GetStringChars(string, nullptr);
    if (!characters)
        return {};
    auto result = Utf16String::from_utf16(Utf16View { reinterpret_cast<char16_t const*>(characters), static_cast<size_t>(length) });
    env->ReleaseStringChars(string, characters);
    return result;
}

Optional<ByteString> byte_string_from_jstring(JNIEnv* env, jstring string)
{
    auto result = string_from_jstring(env, string);
    if (!result.has_value())
        return {};
    return result->to_byte_string();
}

Optional<Vector<ByteString>> byte_strings_from_jarray(JNIEnv* env, jobjectArray array)
{
    Vector<ByteString> strings;
    if (!array)
        return strings;
    auto length = env->GetArrayLength(array);
    strings.ensure_capacity(length);
    for (jsize i = 0; i < length; ++i) {
        auto element = static_cast<jstring>(env->GetObjectArrayElement(array, i));
        auto string = byte_string_from_jstring(env, element);
        env->DeleteLocalRef(element);
        if (!string.has_value())
            return {};
        strings.unchecked_append(string.release_value());
    }
    return strings;
}

}
