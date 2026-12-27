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

namespace Ladybird {

class WebViewImplementationNative;

// The engine runs on a thread of its own, with an event loop of LibCore. Calls from the application's threads reach it
// through this, which returns false if the engine is not running.
bool run_on_engine_thread(Function<void()>);

// What only the engine thread uses.
Core::AnonymousBuffer const& engine_theme();
WebViewImplementationNative* tab_with_id(i64 tab_id);

// Tells the Kotlin side of a tab what its page shows now. Called on the engine thread.
void report_tab_state(i64 tab_id, String const& url, String const& title, bool is_loading, bool can_go_back, bool can_go_forward);

}
