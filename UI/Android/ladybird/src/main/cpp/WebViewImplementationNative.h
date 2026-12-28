/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/NonnullOwnPtr.h>
#include <AK/Time.h>
#include <LibWebView/HeadlessWebView.h>
#include <android/native_window.h>

namespace Ladybird {

// The page of one tab. It lives on the engine thread, which the Kotlin side reaches through LadybirdTab. The Compositor
// paints the page's frames into backing stores in shared memory, which this copies into the Surface that the
// application shows the tab in.
class WebViewImplementationNative final : public WebView::HeadlessWebView {
public:
    static ErrorOr<NonnullOwnPtr<WebViewImplementationNative>> create(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate);
    virtual ~WebViewImplementationNative() override;

    // What the application shows the page in: a window of a size in physical pixels, whose bottom rows something else,
    // such as the soft keyboard, covers.
    struct WindowGeometry {
        Web::DevicePixelSize size;
        double device_pixel_ratio { 1 };
        int obscured_bottom { 0 };
    };

    // Takes over a reference to the window. Null detaches the tab from its window.
    void set_window(ANativeWindow*, WindowGeometry);
    void resize(WindowGeometry);
    // Copies the frame on display into the window again.
    void redraw() { paint_into_window(); }

    // Lays the page out as wide as a desktop's, scaled down to fit, and reloads it.
    void set_desktop_mode(bool);

    void tap(Web::DevicePixelPoint);
    void scroll(Web::DevicePixelPoint, Gfx::FloatPoint delta, Web::ScrollGesturePhase);
    void key(Web::KeyEvent::Type, Web::UIEvents::KeyCode, u32 code_point);

    // Starts timing a navigation that the user asked for, from before the engine knows which process loads the page.
    void note_navigation_requested();

private:
    WebViewImplementationNative(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate);

    void apply_window_geometry();
    void paint_into_window();
    void scroll_caret_into_view();
    void report_state() const;
    void report_input_method_state() const;
    void report_favicon(Optional<Gfx::Bitmap const&>, Optional<URL::URL const&> icon_url) const;
    void did_change_loading_state(bool is_loading);
    void log_page_load_timing();

    // ^WebView::ViewImplementation
    virtual void did_change_state() override;

    i64 m_tab_id { 0 };
    ANativeWindow* m_window { nullptr };
    WindowGeometry m_window_geometry;
    bool m_is_desktop_mode { false };
    // The things that delay the load event of the page, such as images and scripts that it still fetches.
    i32 m_resources_delaying_load { 0 };

    // How long a page takes to show and to load, and what copying its frames into the window costs, which the tab
    // logs when the page has loaded (docs/android-performance.md in Lienka).
    struct PageLoadTiming {
        Optional<MonotonicTime> requested;
        Optional<MonotonicTime> started;
        Optional<MonotonicTime> first_frame;
    };
    PageLoadTiming m_page_load_timing;
    // When the tab got a window, until it copies its first frame into it.
    Optional<MonotonicTime> m_shown_at;
    struct FrameCopyStatistics {
        u32 frames { 0 };
        AK::Duration total;
        AK::Duration longest;
    };
    FrameCopyStatistics m_frame_copy_statistics;
};

}
