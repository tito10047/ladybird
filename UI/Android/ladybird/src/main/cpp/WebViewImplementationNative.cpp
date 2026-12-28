/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "WebViewImplementationNative.h"
#include "LadybirdEngine.h"
#include <AK/GenericShorthands.h>
#include <AK/ScopeGuard.h>
#include <AK/Utf16String.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibWebView/PageBackingStores.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/trace.h>
#include <string.h>

namespace Ladybird {

ErrorOr<NonnullOwnPtr<WebViewImplementationNative>> WebViewImplementationNative::create(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate is_private)
{
    auto view = adopt_own(*new WebViewImplementationNative(tab_id, move(theme), is_private));
    TRY(view->initialize_tab(Web::HTML::VisibilityState::Hidden));
    // The view reads the frames from shared memory, so the Compositor hands each over once it is painted.
    view->set_presents_from_cpu_memory(true);
    return view;
}

WebViewImplementationNative::WebViewImplementationNative(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate is_private)
    // NB: The page has no size until the application gives the tab a surface.
    : HeadlessWebView(move(theme), { 1, 1 }, is_private)
    , m_tab_id(tab_id)
{
    on_ready_to_paint = [this] {
        // A frame that arrives after the tab lost its window, before the Compositor knows that the page is hidden,
        // is the one to show when the tab comes back (see set_window()).
        if (!m_window)
            m_backing_stores->keep_front_as_backup();
        paint_into_window();
    };
    on_url_change = [this](auto const&) {
        report_state();
    };
    on_title_change = [this](auto const&) {
        report_state();
    };
    on_loading_state_change = [this](bool is_loading) {
        did_change_loading_state(is_loading);
        report_state();
    };
    on_resource_status_change = [this](i32 count_waiting) {
        m_resources_delaying_load = count_waiting;
        report_state();
    };
    on_input_method_state_change = [this] {
        report_input_method_state();
    };
    on_favicon_change = [this](Optional<Gfx::Bitmap const&> favicon, Optional<URL::URL const&> icon_url) {
        report_favicon(favicon, icon_url);
    };
    on_finish_handling_mouse_event = [this](Web::MouseEvent const& event, Web::EventResult result) {
        // As the Qt UI does, a click that leaves a field that takes text focused asks for the soft keyboard, even if the
        // field had the focus already, which brings back a keyboard that the user closed. The page reports its input
        // method state before it finishes handling the mouseup, so the state is the one the click left behind.
        if (event.type == Web::MouseEvent::Type::MouseUp && event.button == Web::UIEvents::MouseButton::Primary && result != Web::EventResult::Dropped) {
            auto const& state = input_method_state();
            if (state.is_enabled && state.input_mode != Web::HTML::InputMode::None)
                report_soft_input_request(m_tab_id);
            return;
        }
        // Only the steps of a touch gesture are the user's: a wheel event without a phase is the one that scrolls the
        // caret above the soft keyboard (scroll_caret_into_view()), after which the application must not hide its
        // toolbar.
        // FIXME: The result does not tell whether the page moved, which a scroller that is at its end does not, but
        //        only whether the page let the gesture be.
        if (event.type == Web::MouseEvent::Type::MouseWheel && event.scroll_gesture_phase != Web::ScrollGesturePhase::None
            && !first_is_one_of(result, Web::EventResult::Dropped, Web::EventResult::Cancelled, Web::EventResult::NothingToScroll))
            report_page_scroll(m_tab_id, static_cast<float>(event.wheel_delta_x), static_cast<float>(event.wheel_delta_y));
    };
}

WebViewImplementationNative::~WebViewImplementationNative()
{
    if (m_window)
        ANativeWindow_release(m_window);
}

void WebViewImplementationNative::set_window(ANativeWindow* window, WindowGeometry geometry)
{
    if (m_window)
        ANativeWindow_release(m_window);
    m_window = window;

    if (!m_window) {
        // The Compositor gives up the backing stores of a hidden page shortly after it is hidden, after which the page
        // would have nothing to show until it paints again, which takes hundreds of milliseconds on a phone (CPU
        // painting). Keeping the frame on display shows it again as soon as the tab gets a window, until a new one.
        m_backing_stores->keep_front_as_backup();
        set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
        set_has_system_focus(false);
        return;
    }

    m_shown_at = MonotonicTime::now();
    resize(geometry);
    set_system_visibility_state(Web::HTML::VisibilityState::Visible);
    set_has_system_focus(true);
    paint_into_window();
}

void WebViewImplementationNative::resize(WindowGeometry geometry)
{
    if (geometry.size.is_empty())
        return;
    bool covers_more = geometry.obscured_bottom > m_window_geometry.obscured_bottom;
    m_window_geometry = geometry;
    if (m_window)
        ANativeWindow_setBuffersGeometry(m_window, geometry.size.width().value(), geometry.size.height().value(), WINDOW_FORMAT_RGBA_8888);
    apply_window_geometry();

    // A soft keyboard that comes up must not hide the field that the user types into.
    if (covers_more)
        scroll_caret_into_view();
}

// The page's viewport is the part of the window that nothing covers. In desktop mode the page is laid out at least as
// wide as on a desktop, and its device pixel ratio shrinks to fit that into the window.
void WebViewImplementationNative::apply_window_geometry()
{
    static constexpr double desktop_viewport_width = 980;

    auto const& geometry = m_window_geometry;
    if (geometry.size.is_empty())
        return;
    auto device_pixel_ratio = geometry.device_pixel_ratio;
    if (m_is_desktop_mode)
        device_pixel_ratio = min(device_pixel_ratio, geometry.size.width().value() / desktop_viewport_width);
    m_device_pixel_ratio = device_pixel_ratio;

    auto visible_height = max(geometry.size.height().value() - max(geometry.obscured_bottom, 0), 1);
    reset_viewport_size({ geometry.size.width().value(), visible_height });
}

void WebViewImplementationNative::set_desktop_mode(bool enabled)
{
    if (m_is_desktop_mode == enabled)
        return;
    m_is_desktop_mode = enabled;
    apply_window_geometry();
    report_state();
    // FIXME: Send the user agent of a desktop browser too, which the engine has only for all tabs at once.
    // A page that the mode is set for before anything loads, as for a new tab, need not reload.
    if (url() != URL::about_blank())
        reload();
}

// Scrolls the page by as much as the caret is below the part of the viewport that it shows, as other browsers do when
// the soft keyboard covers the focused field.
// FIXME: The page gets this as a wheel event, as the view has no other way to scroll it.
void WebViewImplementationNative::scroll_caret_into_view()
{
    static constexpr int margin_in_css_pixels = 16;

    auto const& state = input_method_state();
    if (!state.is_enabled || !state.caret_rect.has_value())
        return;
    auto viewport_height = viewport_size().height().value();
    auto margin = static_cast<int>(margin_in_css_pixels * m_device_pixel_ratio);
    auto caret_bottom = state.caret_rect->bottom().value() + margin;
    if (caret_bottom <= viewport_height)
        return;
    auto position = Web::DevicePixelPoint { state.caret_rect->x().value(), min(state.caret_rect->y().value(), viewport_height - 1) };
    scroll(position, { 0, static_cast<float>(caret_bottom - viewport_height) }, Web::ScrollGesturePhase::None);
}

// Copies the frame on display into the window. Ladybird's bitmaps are BGRA, which Android's software surfaces do not
// have, so the copy swaps the red and blue channels.
// NB: The whole frame is copied, even when only a part of it changed: Android keeps the rest of the buffer when given a
//     dirty rectangle (ANativeWindow_lock), but it does that by copying it back from the buffer before, and locking a
//     buffer flushes the CPU caches of all of it, so a partial copy was measured to cost more (docs/android-performance.md
//     in Lienka).
void WebViewImplementationNative::paint_into_window()
{
    if (!m_window)
        return;
    auto frame = backing_stores().displayed_frame();
    if (!frame.has_value() || !frame->shared_image_buffer)
        return;
    auto bitmap = frame->shared_image_buffer->bitmap_if_present();
    if (!bitmap)
        return;

    ATrace_beginSection("Ladybird copy frame");
    ScopeGuard end_trace_section = [] { ATrace_endSection(); };
    auto copy_started = MonotonicTime::now();

    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(m_window, &buffer, nullptr) != 0)
        return;
    if (buffer.format != WINDOW_FORMAT_RGBA_8888 && buffer.format != WINDOW_FORMAT_RGBX_8888) {
        ANativeWindow_unlockAndPost(m_window);
        return;
    }

    auto width = min(buffer.width, bitmap->width());
    auto height = min(buffer.height, bitmap->height());
    bool swaps_red_and_blue = bitmap->format() == Gfx::BitmapFormat::BGRA8888 || bitmap->format() == Gfx::BitmapFormat::BGRx8888;

    for (int y = 0; y < buffer.height; ++y) {
        auto* destination = reinterpret_cast<u32*>(static_cast<u8*>(buffer.bits) + static_cast<size_t>(y) * buffer.stride * sizeof(u32));
        if (y >= height) {
            memset(destination, 0xff, static_cast<size_t>(buffer.width) * sizeof(u32));
            continue;
        }
        auto const* source = bitmap->scanline(y);
        if (swaps_red_and_blue) {
            for (int x = 0; x < width; ++x) {
                auto pixel = source[x];
                destination[x] = (pixel & 0xff00ff00) | ((pixel & 0x00ff0000) >> 16) | ((pixel & 0x000000ff) << 16);
            }
        } else {
            memcpy(destination, source, static_cast<size_t>(width) * sizeof(u32));
        }
        if (width < buffer.width)
            memset(destination + width, 0xff, static_cast<size_t>(buffer.width - width) * sizeof(u32));
    }

    ANativeWindow_unlockAndPost(m_window);

    auto now = MonotonicTime::now();
    auto copy_time = now - copy_started;
    ++m_frame_copy_statistics.frames;
    m_frame_copy_statistics.total += copy_time;
    m_frame_copy_statistics.longest = max(m_frame_copy_statistics.longest, copy_time);
    // NB: The Compositor sends a frame only when something in it changes, so the first one after the navigation started
    //     is usually of the new page; an animation on the page before it can send one earlier.
    if (m_page_load_timing.started.has_value() && !m_page_load_timing.first_frame.has_value())
        m_page_load_timing.first_frame = now;
    if (m_shown_at.has_value()) {
        auto line = ByteString::formatted("shown {}: first frame after {} ms", url().serialize(), (now - *m_shown_at).to_milliseconds());
        __android_log_write(ANDROID_LOG_INFO, "LadybirdTiming", line.characters());
        m_shown_at.clear();
    }
}

void WebViewImplementationNative::note_navigation_requested()
{
    m_page_load_timing = {};
    m_page_load_timing.requested = MonotonicTime::now();
}

void WebViewImplementationNative::did_change_loading_state(bool is_loading)
{
    if (is_loading) {
        if (!m_page_load_timing.requested.has_value())
            m_page_load_timing = {};
        m_page_load_timing.started = MonotonicTime::now();
        m_frame_copy_statistics = {};
        return;
    }
    if (m_page_load_timing.started.has_value())
        log_page_load_timing();
    m_page_load_timing = {};
}

// One line per page in logcat (tag LadybirdTiming), from the navigation that the user asked for in the application, or
// else from when the page started loading (a link, a script), to its first frame in the window and to its load event.
void WebViewImplementationNative::log_page_load_timing()
{
    auto const& timing = m_page_load_timing;
    auto origin = timing.requested.value_or(*timing.started);
    auto milliseconds_since_origin = [&](MonotonicTime time) { return (time - origin).to_milliseconds(); };
    auto loaded = milliseconds_since_origin(MonotonicTime::now());
    auto first_frame = timing.first_frame.has_value() ? ByteString::number(milliseconds_since_origin(*timing.first_frame)) : ByteString("?"sv);
    auto const& copies = m_frame_copy_statistics;
    auto average_copy_us = copies.frames ? copies.total.to_microseconds() / copies.frames : 0;
    auto line = ByteString::formatted("{} {}: first frame after {} ms, load after {} ms; {} frames copied, {} us on average, at most {} us",
        timing.requested.has_value() ? "navigation"sv : "page"sv, url().serialize(), first_frame, loaded, copies.frames, average_copy_us, copies.longest.to_microseconds());
    __android_log_write(ANDROID_LOG_INFO, "LadybirdTiming", line.characters());
}

void WebViewImplementationNative::tap(Web::DevicePixelPoint position)
{
    auto make_event = [&](Web::MouseEvent::Type type, Web::UIEvents::MouseButton button, Web::UIEvents::MouseButton buttons) {
        return Web::MouseEvent {
            type,
            position,
            position,
            button,
            buttons,
            Web::UIEvents::KeyModifier::Mod_None,
            0,
            0,
            0,
            0,
            Web::WheelDeltaPrecision::Discrete,
            Web::ScrollGesturePhase::None,
            1,
            nullptr,
        };
    };
    enqueue_input_event(make_event(Web::MouseEvent::Type::MouseMove, Web::UIEvents::MouseButton::None, Web::UIEvents::MouseButton::None));
    enqueue_input_event(make_event(Web::MouseEvent::Type::MouseDown, Web::UIEvents::MouseButton::Primary, Web::UIEvents::MouseButton::Primary));
    enqueue_input_event(make_event(Web::MouseEvent::Type::MouseUp, Web::UIEvents::MouseButton::Primary, Web::UIEvents::MouseButton::None));
}

void WebViewImplementationNative::scroll(Web::DevicePixelPoint position, Gfx::FloatPoint delta, Web::ScrollGesturePhase phase)
{
    enqueue_input_event(Web::MouseEvent {
        Web::MouseEvent::Type::MouseWheel,
        position,
        position,
        Web::UIEvents::MouseButton::None,
        Web::UIEvents::MouseButton::None,
        Web::UIEvents::KeyModifier::Mod_None,
        delta.x(),
        delta.y(),
        Web::wheel_tick_120ths_from_pixel_delta(delta.x(), Web::WheelDeltaPrecision::Precise),
        Web::wheel_tick_120ths_from_pixel_delta(delta.y(), Web::WheelDeltaPrecision::Precise),
        Web::WheelDeltaPrecision::Precise,
        phase,
        0,
        nullptr,
    });
}

void WebViewImplementationNative::key(Web::KeyEvent::Type type, Web::UIEvents::KeyCode key, u32 code_point)
{
    enqueue_input_event(Web::KeyEvent {
        .type = type,
        .key = key,
        .modifiers = Web::UIEvents::KeyModifier::Mod_None,
        .code_point = code_point,
        .repeat = false,
        .should_insert_text = type == Web::KeyEvent::Type::KeyDown && code_point != 0,
    });
}

void WebViewImplementationNative::did_change_state()
{
    report_state();
}

void WebViewImplementationNative::report_state() const
{
    report_tab_state(m_tab_id, {
                                   .url = url().serialize(),
                                   .title = title().to_utf8_but_should_be_ported_to_utf16(),
                                   .is_loading = is_loading(),
                                   .can_go_back = can_navigate_back(),
                                   .can_go_forward = can_navigate_forward(),
                                   .resources_delaying_load = m_resources_delaying_load,
                                   .is_desktop_mode = m_is_desktop_mode,
                               });
}

// The icon goes to the application as PNG, which it decodes and may keep in a cache of icons as it is.
void WebViewImplementationNative::report_favicon(Optional<Gfx::Bitmap const&> favicon, Optional<URL::URL const&> icon_url) const
{
    if (!favicon.has_value()) {
        report_tab_favicon(m_tab_id, {}, {});
        return;
    }
    auto png = Gfx::PNGWriter::encode(*favicon);
    if (png.is_error()) {
        warnln("Ladybird: Could not encode the favicon of a page: {}", png.error());
        report_tab_favicon(m_tab_id, {}, {});
        return;
    }
    Optional<String> url;
    if (icon_url.has_value())
        url = icon_url->serialize();
    report_tab_favicon(m_tab_id, png.value().bytes(), url);
}

void WebViewImplementationNative::report_input_method_state() const
{
    report_tab_input_method_state(m_tab_id, input_method_state());
}

}
