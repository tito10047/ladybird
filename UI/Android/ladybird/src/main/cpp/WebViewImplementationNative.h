/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/NonnullOwnPtr.h>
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

    // Takes over a reference to the window. Null detaches the tab from its window.
    void set_window(ANativeWindow*, Web::DevicePixelSize, double device_pixel_ratio);
    void resize(Web::DevicePixelSize, double device_pixel_ratio);

    void tap(Web::DevicePixelPoint);
    void scroll(Web::DevicePixelPoint, Gfx::FloatPoint delta, Web::ScrollGesturePhase);
    void key(Web::KeyEvent::Type, Web::UIEvents::KeyCode, u32 code_point);

private:
    WebViewImplementationNative(i64 tab_id, Core::AnonymousBuffer theme, WebView::IsPrivate);

    void paint_into_window();
    void report_state() const;

    // ^WebView::ViewImplementation
    virtual void did_change_state() override;

    i64 m_tab_id { 0 };
    ANativeWindow* m_window { nullptr };
};

}
