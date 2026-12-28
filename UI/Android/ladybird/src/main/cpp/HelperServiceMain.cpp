/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// The entry point of a helper process on Android. Android does not let an application run executables of its own, so
// each helper (WebContent, RequestServer, ...) is built as a library, which a service of the application loads in a
// process of its own. The service hands this the arguments, environment and handles that the UI gave the helper as it
// launched it, and this runs the helper's own ladybird_main() with them, as the kernel would run the executable.

#include "JNIHelpers.h"
#include <AK/ByteString.h>
#include <AK/Format.h>
#include <AK/Optional.h>
#include <AK/ScopeGuard.h>
#include <AK/Vector.h>
#include <LibCore/Handle.h>
#include <LibCore/InheritedHandles.h>
#include <LibMain/Main.h>
#include <LibSandbox/Seccomp.h>
#include <jni.h>
#include <stdlib.h>
#include <unistd.h>

namespace {

// Keep in sync with HelperService.kt.
enum class HandleKind : jint {
    Handle = 0,
    Socket = 1,
};

enum class SandboxPolicy : jint {
    // The filter that every helper gets.
    Helper = 0,
    // A helper that handles the web's content in an isolated process (the renderer, the image decoder, the media
    // server) also has no use for Binder or the network. The service took what it needed over Binder before this runs.
    UntrustedContent = 1,
    // A helper that runs as the application for the media services of the system (MediaCodec, AAudio), which it
    // reaches over Binder. It has no use for the network.
    MediaHelper = 2,
};

Optional<Sandbox::AndroidHelperPolicy> filter_policy(SandboxPolicy policy)
{
    switch (policy) {
    case SandboxPolicy::Helper:
        return Sandbox::AndroidHelperPolicy {};
    case SandboxPolicy::UntrustedContent:
        return Sandbox::AndroidHelperPolicy { .binder_access = Sandbox::BinderAccess::WriteReadOnly, .network_access = Sandbox::NetworkAccess::Denied };
    case SandboxPolicy::MediaHelper:
        return Sandbox::AndroidHelperPolicy { .binder_access = Sandbox::BinderAccess::Full, .network_access = Sandbox::NetworkAccess::Denied };
    }
    return {};
}

}

extern "C" JNIEXPORT jint JNICALL Java_sk_mostka_lienka_ladybird_HelperService_nativeRunHelper(JNIEnv*, jobject, jobjectArray, jobjectArray, jobjectArray, jintArray, jintArray, jint);

extern "C" JNIEXPORT jint JNICALL Java_sk_mostka_lienka_ladybird_HelperService_nativeRunHelper(
    JNIEnv* env, jobject, jobjectArray java_arguments, jobjectArray java_environment, jobjectArray java_handle_names, jintArray java_handle_kinds, jintArray java_handles, jint java_sandbox_policy)
{
    static constexpr jint failure_exit_code = 1;

    // What the helper writes to stderr (the messages of its Rust code, for one) would be lost otherwise.
    Ladybird::forward_standard_streams_to_log();
    // The service ends the process as soon as this returns, so what the helper wrote last goes to the log first.
    ScopeGuard finish_forwarding = [] { Ladybird::finish_forwarding_standard_streams(); };

    auto arguments = Ladybird::byte_strings_from_jarray(env, java_arguments);
    auto environment = Ladybird::byte_strings_from_jarray(env, java_environment);
    auto handle_names = Ladybird::byte_strings_from_jarray(env, java_handle_names);
    if (!arguments.has_value() || arguments->is_empty() || !environment.has_value() || !handle_names.has_value()) {
        warnln("Ladybird helper: The launch message is malformed");
        return failure_exit_code;
    }

    auto handle_count = static_cast<size_t>(env->GetArrayLength(java_handles));
    if (handle_count != handle_names->size() || static_cast<size_t>(env->GetArrayLength(java_handle_kinds)) != handle_count) {
        warnln("Ladybird helper: The launch message has handles without names");
        return failure_exit_code;
    }
    Vector<jint> handles;
    handles.resize(handle_count);
    Vector<jint> handle_kinds;
    handle_kinds.resize(handle_count);
    env->GetIntArrayRegion(java_handles, 0, static_cast<jsize>(handle_count), handles.data());
    env->GetIntArrayRegion(java_handle_kinds, 0, static_cast<jsize>(handle_count), handle_kinds.data());

    for (auto const& entry : *environment) {
        auto separator = entry.find('=');
        if (!separator.has_value() || *separator == 0) {
            warnln("Ladybird helper: The launch message has a malformed environment variable");
            return failure_exit_code;
        }
        // The table of inherited handles is made below, for the descriptors as they are in this process.
        if (Core::is_inherited_handles_environment_entry(entry))
            continue;
        auto name = entry.substring(0, *separator);
        auto value = entry.substring(*separator + 1);
        if (setenv(name.characters(), value.characters(), 1) != 0) {
            warnln("Ladybird helper: Could not set an environment variable: {}", strerror(errno));
            return failure_exit_code;
        }
    }

    // The service took the descriptors over from the message, and they are ours to hand to the helper now. They go to it
    // as the kernel would hand them to an executable: open, and named in the INHERITED_HANDLES environment variable, where
    // both the C++ helpers (Core::take_inherited_socket) and the Rust ones (RequestServer) look for them.
    Vector<Core::Handle> plain_handles;
    Vector<Core::SocketHandle> socket_handles;
    plain_handles.ensure_capacity(handle_count);
    socket_handles.ensure_capacity(handle_count);
    Vector<Core::InheritedHandle> inherited_handles;
    for (size_t i = 0; i < handle_count; ++i) {
        switch (static_cast<HandleKind>(handle_kinds[i])) {
        case HandleKind::Handle:
            plain_handles.unchecked_append(Core::Handle::adopt(handles[i]));
            inherited_handles.append({ (*handle_names)[i], plain_handles.last() });
            break;
        case HandleKind::Socket:
            socket_handles.unchecked_append(Core::SocketHandle::adopt(handles[i]));
            inherited_handles.append({ (*handle_names)[i], socket_handles.last() });
            break;
        default:
            warnln("Ladybird helper: The launch message has a handle of an unknown kind");
            return failure_exit_code;
        }
    }
    if (!inherited_handles.is_empty()) {
        auto entry = Core::inherited_handles_environment_entry(inherited_handles);
        if (entry.is_error()) {
            warnln("Ladybird helper: The launch message has handles that cannot be inherited: {}", entry.error());
            return failure_exit_code;
        }
        auto value = entry.value().substring_view(Core::inherited_handles_environment_variable.length() + 1);
        if (setenv(ByteString { Core::inherited_handles_environment_variable }.characters(), ByteString { value }.characters(), 1) != 0) {
            warnln("Ladybird helper: Could not set an environment variable: {}", strerror(errno));
            return failure_exit_code;
        }
        // The helper owns the descriptors now.
        for (auto& handle : plain_handles)
            (void)handle.release();
        for (auto& handle : socket_handles)
            (void)handle.release();
    }

    // NB: The filter is installed before the helper runs any code of its own, and a helper that cannot have it does not
    //     run at all.
    auto policy = filter_policy(static_cast<SandboxPolicy>(java_sandbox_policy));
    if (!policy.has_value()) {
        warnln("Ladybird helper: The launch message asks for an unknown sandbox policy");
        return failure_exit_code;
    }
    if (auto result = Sandbox::install_android_helper_filter(*policy); result.is_error()) {
        warnln("Ladybird helper: Could not install the sandbox filter: {}", result.error());
        return failure_exit_code;
    }

    Vector<StringView> argument_views;
    Vector<char*> argv;
    for (auto& argument : *arguments) {
        argument_views.append(argument);
        argv.append(const_cast<char*>(argument.characters()));
    }
    argv.append(nullptr);

    Main::Arguments main_arguments {
        .argc = static_cast<int>(argument_views.size()),
        .argv = argv.data(),
        .strings = argument_views.span(),
    };

    auto result = ladybird_main(main_arguments);
    if (result.is_error()) {
        warnln("Ladybird helper {}: {}", (*arguments)[0], result.error());
        return Main::return_code_for_errors();
    }
    return result.value();
}
