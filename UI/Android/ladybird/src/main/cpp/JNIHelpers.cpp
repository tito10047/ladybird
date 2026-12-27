/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "JNIHelpers.h"
#include <AK/Atomic.h>
#include <AK/Format.h>
#include <AK/Utf16View.h>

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
