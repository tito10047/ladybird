/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibWebView/ViewImplementation.h>

namespace Ladybird {

class WebViewImplementationNative;

// The engine runs on a thread of its own, with an event loop of LibCore. Calls from the application's threads reach it
// through this, which returns false if the engine is not running.
bool run_on_engine_thread(Function<void()>);

// What only the engine thread uses.
Core::AnonymousBuffer const& engine_theme();
WebViewImplementationNative* tab_with_id(i64 tab_id);

struct TabState {
    String url;
    String title;
    bool is_loading { false };
    bool can_go_back { false };
    bool can_go_forward { false };
    i32 resources_delaying_load { 0 };
    bool is_desktop_mode { false };
};

// These tell the Kotlin side of a tab about its page. They are called on the engine thread.
void report_tab_state(i64 tab_id, TabState const&);
void report_tab_input_method_state(i64 tab_id, WebView::ViewImplementation::InputMethodState const&);
// A click left a field that takes text focused, so the soft keyboard is to come up.
void report_soft_input_request(i64 tab_id);
// The page let a scroll gesture of the user scroll it, by a delta in physical pixels.
void report_page_scroll(i64 tab_id, float delta_x, float delta_y);
// The icon of the page changed, given as PNG, or it has none. The URL is where the icon came from, if it did.
void report_tab_favicon(i64 tab_id, Optional<ReadonlyBytes> png, Optional<String> const& icon_url);

}
