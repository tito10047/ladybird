/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// Android does not let an application run executables of its own, so LibCore hands every spawn to this launcher. It
// passes what the helper would have been started with (arguments, environment and inherited handles) to the Kotlin
// side, which starts a service of the application for the helper and gives it these over Binder.
//
// Based on the helper launcher of the Android port by TenLux (BSD-2-Clause).

#include "HelperLauncher.h"
#include "JNIHelpers.h"
#include "LadybirdEngine.h"
#include <AK/Atomic.h>
#include <AK/Format.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/ScopeGuard.h>
#include <LibCore/Process.h>
#include <LibCore/System.h>
#include <LibWebView/Application.h>
#include <LibWebView/ProcessManager.h>
#include <fcntl.h>
#include <unistd.h>

namespace Ladybird {

// Keep in sync with HelperService.kt.
static constexpr jint handle_kind_handle = 0;
static constexpr jint handle_kind_socket = 1;

static constexpr auto binary_directory_variable = "LADYBIRD_BINARY_DIRECTORY"sv;

class HelperLauncher final : public Core::HelperProcessLauncher {
public:
    HelperLauncher(jobject kotlin_launcher, jmethodID launch_method, jmethodID terminate_method, ByteString binary_directory)
        : m_kotlin_launcher(kotlin_launcher)
        , m_launch_method(launch_method)
        , m_terminate_method(terminate_method)
        , m_binary_directory(move(binary_directory))
    {
    }

    virtual ErrorOr<pid_t> spawn(Core::ProcessSpawnOptions const& options) override
    {
        // A service gets only what is listed here. Anything else that a spawn could ask for would be dropped silently,
        // so such a spawn fails instead.
        if (!options.file_actions.is_empty() || !options.standard_output.is_inherited() || !options.standard_error.is_inherited() || options.sandbox)
            return Error::from_string_literal("A helper on Android cannot be given file actions, standard streams or a launch sandbox");
        if (options.name.is_empty())
            return Error::from_string_literal("A helper on Android needs a name");

        auto helper_id = m_next_helper_id.fetch_add(1);
        if (helper_id < first_helper_id)
            return Error::from_string_literal("No helper identifiers are left");

        JavaEnvironment env;

        auto string_class = env->FindClass("java/lang/String");
        ScopeGuard delete_string_class = [&] { env->DeleteLocalRef(string_class); };

        // Null, with the exception cleared, if Java could not make the array.
        auto make_string_array = [&](Vector<ByteString> const& strings) -> jobjectArray {
            auto array = env->NewObjectArray(static_cast<jsize>(strings.size()), string_class, nullptr);
            if (!array) {
                env.clear_pending_exception("a helper's launch"sv);
                return nullptr;
            }
            for (size_t i = 0; i < strings.size(); ++i) {
                auto string = env.jstring_from_ak_string(strings[i]);
                if (string)
                    env->SetObjectArrayElement(array, static_cast<jsize>(i), string);
                if (!string || env.clear_pending_exception("a helper's launch"sv)) {
                    if (string)
                        env->DeleteLocalRef(string);
                    env->DeleteLocalRef(array);
                    return nullptr;
                }
                env->DeleteLocalRef(string);
            }
            return array;
        };

        Vector<ByteString> arguments;
        arguments.append(options.name);
        for (auto const& argument : options.arguments)
            arguments.append(argument);

        Vector<ByteString> environment;
        if (options.environment.has_value())
            environment.extend(*options.environment);
        environment.append(ByteString::formatted("{}={}", binary_directory_variable, m_binary_directory));

        Vector<ByteString> handle_names;
        Vector<jint> handle_kinds;
        Vector<jint> handles;
        ArmedScopeGuard close_handles_on_failure = [&] {
            for (auto fd : handles)
                ::close(fd);
        };
        for (auto const& inherited : options.inherited_handles) {
            struct NativeHandle {
                int fd;
                jint kind;
            };
            auto native = inherited.handle().visit(
                [](NonnullRawPtr<Core::Handle const> handle) { return NativeHandle { handle->native(), handle_kind_handle }; },
                [](NonnullRawPtr<Core::SocketHandle const> socket) { return NativeHandle { socket->native(), handle_kind_socket }; });
            // The service takes the copy over, as a child process would take over its inherited descriptor.
            auto copy = TRY(Core::System::fcntl(native.fd, F_DUPFD_CLOEXEC, 0));
            handles.append(copy);
            handle_names.append(inherited.name());
            handle_kinds.append(native.kind);
        }

        auto java_name = env.jstring_from_ak_string(options.name);
        auto java_arguments = make_string_array(arguments);
        auto java_environment = make_string_array(environment);
        auto java_handle_names = make_string_array(handle_names);
        auto java_handle_kinds = env->NewIntArray(static_cast<jsize>(handle_kinds.size()));
        auto java_handles = env->NewIntArray(static_cast<jsize>(handles.size()));
        ScopeGuard delete_local_references = [&] {
            for (jobject reference : { static_cast<jobject>(java_name), static_cast<jobject>(java_arguments), static_cast<jobject>(java_environment), static_cast<jobject>(java_handle_names), static_cast<jobject>(java_handle_kinds), static_cast<jobject>(java_handles) }) {
                if (reference)
                    env->DeleteLocalRef(reference);
            }
        };
        if (!java_name || !java_arguments || !java_environment || !java_handle_names || !java_handle_kinds || !java_handles) {
            env.clear_pending_exception("a helper's launch"sv);
            return Error::from_string_literal("Could not make the launch message of a helper");
        }
        env->SetIntArrayRegion(java_handle_kinds, 0, static_cast<jsize>(handle_kinds.size()), handle_kinds.data());
        env->SetIntArrayRegion(java_handles, 0, static_cast<jsize>(handles.size()), handles.data());

        // NB: From here on the Kotlin side owns the descriptors, whether or not it can launch the helper.
        close_handles_on_failure.disarm();
        auto launched = env->CallBooleanMethod(m_kotlin_launcher, m_launch_method, java_name, static_cast<jlong>(helper_id), java_arguments, java_environment, java_handle_names, java_handle_kinds, java_handles);
        if (env.clear_pending_exception("a helper's launch"sv) || !launched)
            return Error::from_string_literal("The application could not start a service for the helper");

        return helper_id;
    }

    virtual ErrorOr<void> terminate(pid_t helper_id, bool) override
    {
        JavaEnvironment env;
        env->CallVoidMethod(m_kotlin_launcher, m_terminate_method, static_cast<jlong>(helper_id));
        if (env.clear_pending_exception("a helper's termination"sv))
            return Error::from_string_literal("The application could not stop the service of the helper");
        return {};
    }

private:
    jobject m_kotlin_launcher { nullptr };
    jmethodID m_launch_method { nullptr };
    jmethodID m_terminate_method { nullptr };
    ByteString m_binary_directory;
    Atomic<pid_t> m_next_helper_id { first_helper_id };
};

void install_helper_launcher(JNIEnv* env, jobject kotlin_launcher, ByteString binary_directory)
{
    // NB: The launcher lives for as long as the process does, also across a restart of the engine.
    static bool s_is_installed = false;
    if (s_is_installed)
        return;
    s_is_installed = true;

    auto launcher_class = env->GetObjectClass(kotlin_launcher);
    auto launch_method = env->GetMethodID(launcher_class, "launch", "(Ljava/lang/String;J[Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;[I[I)Z");
    auto terminate_method = env->GetMethodID(launcher_class, "terminate", "(J)V");
    env->DeleteLocalRef(launcher_class);
    VERIFY(launch_method && terminate_method);

    Core::Process::install_helper_process_launcher(make<HelperLauncher>(env->NewGlobalRef(kotlin_launcher), launch_method, terminate_method, move(binary_directory)));
}

}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_HelperLauncher_nativeHelperDidExit(JNIEnv*, jobject, jlong);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_HelperLauncher_nativeHelperDidExit(JNIEnv*, jobject, jlong helper_id)
{
    Ladybird::run_on_engine_thread([helper_id] {
        WebView::Application::process_manager().report_process_exit(static_cast<pid_t>(helper_id));
    });
}
