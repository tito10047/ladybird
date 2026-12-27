/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "WebViewImplementationNative.h"
#include "LadybirdEngine.h"
#include <AK/Utf16String.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibWebView/PageBackingStores.h>
#include <android/native_window.h>
#include <string.h>

namespace Ladybird {

ErrorOr<NonnullOwnPtr<WebViewImplementationNative>> WebViewImplementationNative::create(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate is_private)
{
    auto view = adopt_own(*new WebViewImplementationNative(tab_id, move(theme), is_private));
    TRY(view->initialize_tab(Web::HTML::VisibilityState::Hidden));
    return view;
}

WebViewImplementationNative::WebViewImplementationNative(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate is_private)
    // NB: The page has no size until the application gives the tab a surface.
    : HeadlessWebView(move(theme), { 1, 1 }, is_private)
    , m_tab_id(tab_id)
{
    on_ready_to_paint = [this] {
        paint_into_window();
    };
    on_url_change = [this](auto const&) {
        report_state();
    };
    on_title_change = [this](auto const&) {
        report_state();
    };
    on_loading_state_change = [this](bool) {
        report_state();
    };
}

WebViewImplementationNative::~WebViewImplementationNative()
{
    if (m_window)
        ANativeWindow_release(m_window);
}

void WebViewImplementationNative::set_window(ANativeWindow* window, Web::DevicePixelSize size, double device_pixel_ratio)
{
    if (m_window)
        ANativeWindow_release(m_window);
    m_window = window;

    if (!m_window) {
        set_system_visibility_state(Web::HTML::VisibilityState::Hidden);
        set_has_system_focus(false);
        return;
    }

    resize(size, device_pixel_ratio);
    set_system_visibility_state(Web::HTML::VisibilityState::Visible);
    set_has_system_focus(true);
    paint_into_window();
}

void WebViewImplementationNative::resize(Web::DevicePixelSize size, double device_pixel_ratio)
{
    if (size.is_empty())
        return;
    if (m_window)
        ANativeWindow_setBuffersGeometry(m_window, size.width().value(), size.height().value(), WINDOW_FORMAT_RGBA_8888);
    m_device_pixel_ratio = device_pixel_ratio;
    reset_viewport_size(size);
}

// Copies the frame on display into the window. Ladybird's bitmaps are BGRA, which Android's software surfaces do not
// have, so the copy swaps the red and blue channels.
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
    report_tab_state(m_tab_id, url().serialize(), title().to_utf8_but_should_be_ported_to_utf16(), is_loading(), can_navigate_back(), can_navigate_forward());
}

}
