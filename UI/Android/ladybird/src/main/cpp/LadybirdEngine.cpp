/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// The native side of LadybirdEngine and LadybirdTab. The engine (WebView::Application and the views of the tabs) runs
// on a thread of its own with an ordinary event loop of LibCore, so the application's main thread never waits for it,
// and it never waits for the main thread. Calls from Kotlin are queued on the engine's event loop. What the engine
// reports goes to Kotlin through static methods, which post it to the main thread.

#include "LadybirdEngine.h"
#include "HelperLauncher.h"
#include "JNIHelpers.h"
#include "WebViewImplementationNative.h"
#include "WindowPresenter.h"
#include <AK/AtomicRefCounted.h>
#include <AK/ConditionVariable.h>
#include <AK/HashMap.h>
#include <AK/LexicalPath.h>
#include <AK/Mutex.h>
#include <AK/NeverDestroyed.h>
#include <LibCore/EventLoop.h>
#include <LibGfx/SystemTheme.h>
#include <LibURL/Parser.h>
#include <LibWebView/Application.h>
#include <LibWebView/Utilities.h>
#include <android/keycodes.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>

namespace Ladybird {

class AndroidApplication final : public WebView::Application {
    WEB_VIEW_APPLICATION(AndroidApplication);

public:
    explicit AndroidApplication(ByteString binary_directory)
        : WebView::Application(move(binary_directory))
    {
    }

private:
    // The application is the only browser process of its profile, which Android starts once.
    virtual bool should_coordinate_browser_process() const override { return false; }

    // A touch scroll arrives as the steps of the gesture, without the momentum after it.
    virtual bool platform_reports_scroll_momentum() const override { return false; }

    // The renderer runs in an isolated process, which cannot read the resources of the application. So the fonts among
    // them are served as installed fonts by the font service of this process, which hands their files over.
    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions&, WebView::WebContentOptions&) override
    {
        auto fonts = String::from_byte_string(LexicalPath::join(WebView::s_ladybird_resource_root, "fonts"sv).string());
        if (!fonts.is_error())
            browser_options.additional_font_directories.append(fonts.release_value());
    }
};

struct EngineState {
    Mutex mutex;
    ConditionVariable condition { mutex };
    enum class Status {
        Stopped,
        Starting,
        Running,
        Failed,
        // The engine ran and stopped. It does not start again in the same process.
        Finished,
    };
    Status status { Status::Stopped };
    RefPtr<Core::WeakEventLoopReference> event_loop;
    pthread_t thread {};

    // What the engine thread starts the engine with.
    ByteString binary_directory;
    Vector<ByteString> arguments;
};

static EngineState& engine_state()
{
    static NeverDestroyed<EngineState> state;
    return *state;
}

// Only used on the engine thread.
static OwnPtr<AndroidApplication>& application()
{
    static NeverDestroyed<OwnPtr<AndroidApplication>> application;
    return *application;
}

static HashMap<i64, NonnullOwnPtr<WebViewImplementationNative>>& tabs()
{
    static NeverDestroyed<HashMap<i64, NonnullOwnPtr<WebViewImplementationNative>>> tabs;
    return *tabs;
}

static Core::AnonymousBuffer& theme()
{
    static NeverDestroyed<Core::AnonymousBuffer> theme;
    return *theme;
}

// The class and methods that tell the Kotlin side of a tab about its page.
static jclass s_tab_class { nullptr };
static jmethodID s_tab_state_method { nullptr };
static jmethodID s_tab_input_method_state_method { nullptr };
static jmethodID s_tab_soft_input_request_method { nullptr };
static jmethodID s_tab_page_scroll_method { nullptr };
static jmethodID s_tab_favicon_method { nullptr };

bool run_on_engine_thread(Function<void()> function)
{
    RefPtr<Core::WeakEventLoopReference> event_loop;
    {
        MutexLocker locker { engine_state().mutex };
        event_loop = engine_state().event_loop;
    }
    return event_loop && event_loop->deferred_invoke(move(function));
}

// Runs the function on the engine thread and waits until it ran, though not longer than the timeout, so that the
// application does not hang should the engine thread. Returns whether the function ran in time.
static bool run_on_engine_thread_and_wait(Function<void()> function, AK::Duration timeout)
{
    class Completion : public AtomicRefCounted<Completion> {
    public:
        Mutex mutex;
        ConditionVariable condition { mutex };
        bool is_done { false };
    };
    auto completion = adopt_ref(*new Completion);

    bool queued = run_on_engine_thread([function = move(function), completion] {
        function();
        MutexLocker locker { completion->mutex };
        completion->is_done = true;
        completion->condition.broadcast();
    });
    if (!queued)
        return false;

    auto deadline = MonotonicTime::now() + timeout;
    MutexLocker locker { completion->mutex };
    while (!completion->is_done) {
        if (!completion->condition.wait_for(deadline - MonotonicTime::now()))
            return false;
    }
    return true;
}

Core::AnonymousBuffer const& engine_theme()
{
    return theme();
}

WebViewImplementationNative* tab_with_id(i64 tab_id)
{
    return tabs().get(tab_id).value_or(nullptr);
}

void report_tab_state(i64 tab_id, TabState const& state)
{
    JavaEnvironment env;
    auto java_url = env.jstring_from_ak_string(state.url);
    auto java_title = env.jstring_from_ak_string(state.title);
    if (java_url && java_title) {
        env->CallStaticVoidMethod(s_tab_class, s_tab_state_method, static_cast<jlong>(tab_id), java_url, java_title,
            state.is_loading, state.can_go_back, state.can_go_forward, static_cast<jint>(state.resources_delaying_load), state.is_desktop_mode);
    }
    env.clear_pending_exception("a tab's state"sv);
    if (java_url)
        env->DeleteLocalRef(java_url);
    if (java_title)
        env->DeleteLocalRef(java_title);
}

void report_tab_input_method_state(i64 tab_id, WebView::ViewImplementation::InputMethodState const& state)
{
    JavaEnvironment env;
    auto text_before_cursor = env.jstring_from_utf16(state.text_before_cursor.utf16_view());
    auto text_after_cursor = env.jstring_from_utf16(state.text_after_cursor.utf16_view());
    if (text_before_cursor && text_after_cursor) {
        auto const& field = state.focused_field;
        env->CallStaticVoidMethod(s_tab_class, s_tab_input_method_state_method, static_cast<jlong>(tab_id), state.is_enabled,
            state.is_sensitive, static_cast<jint>(to_underlying(state.input_mode)), static_cast<jint>(state.cursor_position),
            static_cast<jint>(state.anchor_position), text_before_cursor, text_after_cursor, state.has_surrounding_text,
            field.has_value(), static_cast<jlong>(field.has_value() ? field->page_id.value() : 0),
            static_cast<jlong>(field.has_value() ? field->element_id.value() : 0));
    }
    env.clear_pending_exception("a tab's input method state"sv);
    if (text_before_cursor)
        env->DeleteLocalRef(text_before_cursor);
    if (text_after_cursor)
        env->DeleteLocalRef(text_after_cursor);
}

void report_soft_input_request(i64 tab_id)
{
    JavaEnvironment env;
    env->CallStaticVoidMethod(s_tab_class, s_tab_soft_input_request_method, static_cast<jlong>(tab_id));
    env.clear_pending_exception("a tab's request for the soft keyboard"sv);
}

void report_page_scroll(i64 tab_id, float delta_x, float delta_y)
{
    JavaEnvironment env;
    env->CallStaticVoidMethod(s_tab_class, s_tab_page_scroll_method, static_cast<jlong>(tab_id), static_cast<jfloat>(delta_x), static_cast<jfloat>(delta_y));
    env.clear_pending_exception("a tab's scroll"sv);
}

void report_tab_favicon(i64 tab_id, Optional<ReadonlyBytes> png, Optional<String> const& icon_url)
{
    JavaEnvironment env;
    jbyteArray java_png = nullptr;
    if (png.has_value()) {
        java_png = env->NewByteArray(static_cast<jsize>(png->size()));
        if (!java_png) {
            env.clear_pending_exception("a tab's favicon"sv);
            return;
        }
        env->SetByteArrayRegion(java_png, 0, static_cast<jsize>(png->size()), reinterpret_cast<jbyte const*>(png->data()));
    }
    jstring java_icon_url = icon_url.has_value() ? env.jstring_from_ak_string(*icon_url) : nullptr;
    env->CallStaticVoidMethod(s_tab_class, s_tab_favicon_method, static_cast<jlong>(tab_id), java_png, java_icon_url);
    env.clear_pending_exception("a tab's favicon"sv);
    if (java_png)
        env->DeleteLocalRef(java_png);
    if (java_icon_url)
        env->DeleteLocalRef(java_icon_url);
}

static void set_status(EngineState::Status status, RefPtr<Core::WeakEventLoopReference> event_loop = {})
{
    auto& state = engine_state();
    MutexLocker locker { state.mutex };
    state.status = status;
    state.event_loop = move(event_loop);
    state.condition.broadcast();
}

static void* engine_thread_main(void*)
{
    // NB: The thread stays attached to the Java VM for as long as it runs, since every report to Kotlin needs it.
    JavaEnvironment env;

    auto& state = engine_state();
    Vector<StringView> argument_views;
    Vector<char*> argv;
    for (auto const& argument : state.arguments) {
        argument_views.append(argument);
        argv.append(const_cast<char*>(argument.characters()));
    }
    argv.append(nullptr);
    Main::Arguments arguments {
        .argc = static_cast<int>(argument_views.size()),
        .argv = argv.data(),
        .strings = argument_views.span(),
    };

    auto application_or_error = AndroidApplication::create(arguments, state.binary_directory);
    if (application_or_error.is_error()) {
        warnln("Ladybird: Could not start the engine: {}", application_or_error.error());
        set_status(EngineState::Status::Failed);
        return nullptr;
    }
    application() = application_or_error.release_value();

    auto theme_path = LexicalPath::join(WebView::s_ladybird_resource_root, "themes"sv, "Default.ini"sv);
    auto theme_or_error = Gfx::load_system_theme(theme_path.string());
    if (theme_or_error.is_error()) {
        warnln("Ladybird: Could not load the theme: {}", theme_or_error.error());
        application() = nullptr;
        set_status(EngineState::Status::Failed);
        return nullptr;
    }
    theme() = theme_or_error.release_value();

    set_status(EngineState::Status::Running, Core::EventLoop::current_weak());

    if (auto result = application()->execute(); result.is_error())
        warnln("Ladybird: The engine stopped: {}", result.error());

    tabs().clear();
    WindowPresenter::destroy_shared_context();
    application() = nullptr;
    set_status(EngineState::Status::Finished);
    return nullptr;
}

}

using namespace Ladybird;

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*)
{
    set_java_vm(vm);
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT jboolean JNICALL Java_sk_mostka_lienka_ladybird_LadybirdEngine_nativeStart(JNIEnv*, jobject, jobject, jstring, jobjectArray, jobjectArray);

extern "C" JNIEXPORT jboolean JNICALL Java_sk_mostka_lienka_ladybird_LadybirdEngine_nativeStart(JNIEnv* env, jobject, jobject helper_launcher, jstring java_binary_directory, jobjectArray java_environment, jobjectArray java_arguments)
{
    auto& state = engine_state();
    {
        MutexLocker locker { state.mutex };
        if (state.status != EngineState::Status::Stopped)
            return state.status == EngineState::Status::Running;
        state.status = EngineState::Status::Starting;
    }

    // What the engine writes to stderr (the messages of its Rust code, for one) would be lost otherwise.
    forward_standard_streams_to_log();

    auto binary_directory = byte_string_from_jstring(env, java_binary_directory);
    auto environment = byte_strings_from_jarray(env, java_environment);
    auto arguments = byte_strings_from_jarray(env, java_arguments);
    if (!binary_directory.has_value() || !environment.has_value() || !arguments.has_value() || arguments->is_empty()) {
        set_status(EngineState::Status::Stopped);
        return false;
    }

    // NB: The class is looked up here, on a thread of the application, whose class loader knows it. The engine thread's
    //     would only know the classes of the system.
    if (!s_tab_class) {
        auto tab_class = env->FindClass("sk/mostka/lienka/ladybird/LadybirdTab");
        VERIFY(tab_class);
        s_tab_class = static_cast<jclass>(env->NewGlobalRef(tab_class));
        env->DeleteLocalRef(tab_class);
        s_tab_state_method = env->GetStaticMethodID(s_tab_class, "onNativeState", "(JLjava/lang/String;Ljava/lang/String;ZZZIZ)V");
        VERIFY(s_tab_state_method);
        s_tab_input_method_state_method = env->GetStaticMethodID(s_tab_class, "onNativeInputMethodState", "(JZZIIILjava/lang/String;Ljava/lang/String;ZZJJ)V");
        VERIFY(s_tab_input_method_state_method);
        s_tab_soft_input_request_method = env->GetStaticMethodID(s_tab_class, "onNativeSoftInputRequest", "(J)V");
        VERIFY(s_tab_soft_input_request_method);
        s_tab_page_scroll_method = env->GetStaticMethodID(s_tab_class, "onNativePageScroll", "(JFF)V");
        VERIFY(s_tab_page_scroll_method);
        s_tab_favicon_method = env->GetStaticMethodID(s_tab_class, "onNativeFavicon", "(J[BLjava/lang/String;)V");
        VERIFY(s_tab_favicon_method);
    }

    // The directories of the profile, which StandardPaths finds through the environment, as on Linux.
    for (auto const& entry : *environment) {
        auto separator = entry.find('=');
        if (!separator.has_value()) {
            set_status(EngineState::Status::Stopped);
            return false;
        }
        setenv(entry.substring(0, *separator).characters(), entry.substring(*separator + 1).characters(), 1);
    }

    install_helper_launcher(env, helper_launcher, *binary_directory);

    state.binary_directory = binary_directory.release_value();
    state.arguments = arguments.release_value();

    // The engine thread gets the stack that the main thread of an executable would have.
    static constexpr size_t engine_thread_stack_size = 8 * MiB;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, engine_thread_stack_size);
    auto result = pthread_create(&state.thread, &attributes, engine_thread_main, nullptr);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        warnln("Ladybird: Could not start the engine thread: {}", strerror(result));
        set_status(EngineState::Status::Stopped);
        return false;
    }
    pthread_setname_np(state.thread, "Ladybird");
    // The engine runs for as long as the process does.
    pthread_detach(state.thread);

    // NB: This is not the main thread (LadybirdEngine.start), as starting the engine takes a while: it opens the profile
    //     and waits for its first helpers to answer.
    MutexLocker locker { state.mutex };
    while (state.status == EngineState::Status::Starting)
        state.condition.wait();
    return state.status == EngineState::Status::Running;
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdEngine_nativeStop(JNIEnv*, jclass);

// Quits the engine's event loop, which closes the tabs and ends the helpers, and waits for the engine thread to finish.
extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdEngine_nativeStop(JNIEnv*, jclass)
{
    bool queued = run_on_engine_thread([] {
        Core::EventLoop::current().quit(0);
    });
    if (!queued)
        return;

    // Should the engine hang as it stops, the application must not hang with it.
    static constexpr auto stop_timeout = AK::Duration::from_seconds(5);
    auto& state = engine_state();
    auto deadline = MonotonicTime::now() + stop_timeout;
    MutexLocker locker { state.mutex };
    while (state.status == EngineState::Status::Running) {
        if (!state.condition.wait_for(deadline - MonotonicTime::now())) {
            warnln("Ladybird: The engine did not stop in time");
            return;
        }
    }
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeCreate(JNIEnv*, jclass, jlong, jboolean);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeCreate(JNIEnv*, jclass, jlong tab_id, jboolean is_private)
{
    run_on_engine_thread([tab_id, is_private] {
        auto view = WebViewImplementationNative::create(tab_id, engine_theme(), is_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No);
        if (view.is_error()) {
            warnln("Ladybird: Could not create a tab: {}", view.error());
            return;
        }
        tabs().set(tab_id, view.release_value());
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeClose(JNIEnv*, jclass, jlong);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeClose(JNIEnv*, jclass, jlong tab_id)
{
    run_on_engine_thread([tab_id] {
        tabs().remove(tab_id);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeLoad(JNIEnv*, jclass, jlong, jstring);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeLoad(JNIEnv* env, jclass, jlong tab_id, jstring java_url)
{
    auto url_string = string_from_jstring(env, java_url);
    if (!url_string.has_value())
        return;
    auto url = URL::Parser::basic_parse(*url_string);
    if (!url.has_value())
        return;
    run_on_engine_thread([tab_id, url = url.release_value()] {
        if (auto* tab = tab_with_id(tab_id)) {
            tab->note_navigation_requested();
            tab->load_from_browser_ui(url);
        }
    });
}

enum class NavigationAction : jint {
    Back = 0,
    Forward = 1,
    Reload = 2,
    Stop = 3,
};

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeNavigate(JNIEnv*, jclass, jlong, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeNavigate(JNIEnv*, jclass, jlong tab_id, jint action)
{
    run_on_engine_thread([tab_id, action] {
        auto* tab = tab_with_id(tab_id);
        if (!tab)
            return;
        if (static_cast<NavigationAction>(action) != NavigationAction::Stop)
            tab->note_navigation_requested();
        switch (static_cast<NavigationAction>(action)) {
        case NavigationAction::Back:
            tab->traverse_the_history_by_delta(-1);
            break;
        case NavigationAction::Forward:
            tab->traverse_the_history_by_delta(1);
            break;
        case NavigationAction::Reload:
            tab->reload();
            break;
        case NavigationAction::Stop:
            tab->stop_loading();
            break;
        }
    });
}

static WebViewImplementationNative::WindowGeometry window_geometry(jint width, jint height, jfloat density, jint obscured_bottom)
{
    return { .size = { width, height }, .device_pixel_ratio = density, .obscured_bottom = obscured_bottom };
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeAttachSurface(JNIEnv*, jclass, jlong, jobject, jint, jint, jfloat, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeAttachSurface(JNIEnv* env, jclass, jlong tab_id, jobject surface, jint width, jint height, jfloat density, jint obscured_bottom)
{
    auto* window = ANativeWindow_fromSurface(env, surface);
    if (!window)
        return;
    bool queued = run_on_engine_thread([tab_id, window, geometry = window_geometry(width, height, density, obscured_bottom)] {
        auto* tab = tab_with_id(tab_id);
        if (!tab) {
            ANativeWindow_release(window);
            return;
        }
        tab->set_window(window, geometry);
    });
    if (!queued)
        ANativeWindow_release(window);
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeResizeSurface(JNIEnv*, jclass, jlong, jint, jint, jfloat, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeResizeSurface(JNIEnv*, jclass, jlong tab_id, jint width, jint height, jfloat density, jint obscured_bottom)
{
    run_on_engine_thread([tab_id, geometry = window_geometry(width, height, density, obscured_bottom)] {
        if (auto* tab = tab_with_id(tab_id))
            tab->resize(geometry);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeRedrawSurface(JNIEnv*, jclass, jlong);

// The system shows the window once this returns, so it waits for the frame on display to be in it. That frame may be
// of the size before a resize; the one of the new size follows once the page is laid out again.
extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeRedrawSurface(JNIEnv*, jclass, jlong tab_id)
{
    static constexpr auto redraw_timeout = AK::Duration::from_milliseconds(100);
    run_on_engine_thread_and_wait([tab_id] {
        if (auto* tab = tab_with_id(tab_id))
            tab->redraw();
    },
        redraw_timeout);
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeSetDesktopMode(JNIEnv*, jclass, jlong, jboolean);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeSetDesktopMode(JNIEnv*, jclass, jlong tab_id, jboolean enabled)
{
    run_on_engine_thread([tab_id, enabled] {
        if (auto* tab = tab_with_id(tab_id))
            tab->set_desktop_mode(enabled);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeDetachSurface(JNIEnv*, jclass, jlong);

// The application may destroy the surface as soon as this returns, so it waits for the engine thread to let go of it.
extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeDetachSurface(JNIEnv*, jclass, jlong tab_id)
{
    // The engine thread never waits for this one, so it lets go of the surface soon. Should it hang, the application
    // must not hang with it: drawing into a surface that is gone only fails.
    static constexpr auto detachment_timeout = AK::Duration::from_seconds(2);
    run_on_engine_thread_and_wait([tab_id] {
        if (auto* tab = tab_with_id(tab_id))
            tab->set_window(nullptr, {});
    },
        detachment_timeout);
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeTap(JNIEnv*, jclass, jlong, jint, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeTap(JNIEnv*, jclass, jlong tab_id, jint x, jint y)
{
    run_on_engine_thread([tab_id, x, y] {
        if (auto* tab = tab_with_id(tab_id))
            tab->tap({ x, y });
    });
}

// Keep in sync with LadybirdTab.kt.
enum class ScrollPhase : jint {
    Ongoing = 0,
    Ended = 1,
};

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeScroll(JNIEnv*, jclass, jlong, jint, jint, jfloat, jfloat, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeScroll(JNIEnv*, jclass, jlong tab_id, jint x, jint y, jfloat delta_x, jfloat delta_y, jint phase)
{
    auto gesture_phase = static_cast<ScrollPhase>(phase) == ScrollPhase::Ended ? Web::ScrollGesturePhase::Ended : Web::ScrollGesturePhase::Ongoing;
    run_on_engine_thread([tab_id, x, y, delta_x, delta_y, gesture_phase] {
        if (auto* tab = tab_with_id(tab_id))
            tab->scroll({ x, y }, { delta_x, delta_y }, gesture_phase);
    });
}

// The key of an Android key code, for the keys that do something besides typing a character.
static Web::UIEvents::KeyCode key_code_from_android(jint android_key_code)
{
    using Web::UIEvents::KeyCode;
    if (android_key_code >= AKEYCODE_A && android_key_code <= AKEYCODE_Z)
        return static_cast<KeyCode>(to_underlying(KeyCode::Key_A) + (android_key_code - AKEYCODE_A));
    if (android_key_code >= AKEYCODE_0 && android_key_code <= AKEYCODE_9)
        return static_cast<KeyCode>(to_underlying(KeyCode::Key_0) + (android_key_code - AKEYCODE_0));
    switch (android_key_code) {
    case AKEYCODE_DEL:
        return KeyCode::Key_Backspace;
    case AKEYCODE_FORWARD_DEL:
        return KeyCode::Key_Delete;
    case AKEYCODE_TAB:
        return KeyCode::Key_Tab;
    case AKEYCODE_ENTER:
    case AKEYCODE_NUMPAD_ENTER:
        return KeyCode::Key_Return;
    case AKEYCODE_ESCAPE:
        return KeyCode::Key_Escape;
    case AKEYCODE_SPACE:
        return KeyCode::Key_Space;
    case AKEYCODE_DPAD_LEFT:
        return KeyCode::Key_Left;
    case AKEYCODE_DPAD_RIGHT:
        return KeyCode::Key_Right;
    case AKEYCODE_DPAD_UP:
        return KeyCode::Key_Up;
    case AKEYCODE_DPAD_DOWN:
        return KeyCode::Key_Down;
    case AKEYCODE_PAGE_UP:
        return KeyCode::Key_PageUp;
    case AKEYCODE_PAGE_DOWN:
        return KeyCode::Key_PageDown;
    case AKEYCODE_MOVE_HOME:
        return KeyCode::Key_Home;
    case AKEYCODE_MOVE_END:
        return KeyCode::Key_End;
    default:
        return KeyCode::Key_Invalid;
    }
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeKey(JNIEnv*, jclass, jlong, jint, jint, jboolean);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeKey(JNIEnv*, jclass, jlong tab_id, jint android_key_code, jint code_point, jboolean is_down)
{
    auto key = key_code_from_android(android_key_code);
    auto type = is_down ? Web::KeyEvent::Type::KeyDown : Web::KeyEvent::Type::KeyUp;
    // Enter and the like type nothing.
    auto typed = code_point >= 0x20 ? static_cast<u32>(code_point) : 0;
    run_on_engine_thread([tab_id, key, type, typed] {
        if (auto* tab = tab_with_id(tab_id))
            tab->key(type, key, typed);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeSetMarkedText(JNIEnv*, jclass, jlong, jstring);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeSetMarkedText(JNIEnv* env, jclass, jlong tab_id, jstring java_text)
{
    auto text = utf16_string_from_jstring(env, java_text);
    if (!text.has_value())
        return;
    run_on_engine_thread([tab_id, text = text.release_value()] {
        if (auto* tab = tab_with_id(tab_id))
            tab->set_marked_text_from_input_method(text);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeCommitText(JNIEnv*, jclass, jlong, jstring, jint, jint);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeCommitText(JNIEnv* env, jclass, jlong tab_id, jstring java_text, jint replacement_start, jint replacement_length)
{
    auto text = utf16_string_from_jstring(env, java_text);
    if (!text.has_value())
        return;
    run_on_engine_thread([tab_id, text = text.release_value(), replacement_start, replacement_length] {
        if (auto* tab = tab_with_id(tab_id))
            tab->commit_text_from_input_method(text, replacement_start, replacement_length);
    });
}

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeFinishComposingText(JNIEnv*, jclass, jlong);

extern "C" JNIEXPORT void JNICALL Java_sk_mostka_lienka_ladybird_LadybirdTab_nativeFinishComposingText(JNIEnv*, jclass, jlong tab_id)
{
    run_on_engine_thread([tab_id] {
        if (auto* tab = tab_with_id(tab_id))
            tab->unmark_text_from_input_method();
    });
}
