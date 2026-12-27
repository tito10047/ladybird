/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.enginetest

import android.annotation.SuppressLint
import android.app.Activity
import android.net.Uri
import android.os.Bundle
import android.util.Log
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.window.OnBackInvokedDispatcher
import sk.mostka.lienka.ladybird.LadybirdEngine
import sk.mostka.lienka.ladybird.LadybirdTab

/**
 * Shows one page with the Ladybird engine, to try the engine out on a device. The page is the URL in the extra "url"
 * (http or https only), by default https://example.org:
 *
 *     adb shell am start -n sk.mostka.lienka.enginetest/.MainActivity --es url https://ladybird.org
 */
class MainActivity : Activity(), SurfaceHolder.Callback {
    private lateinit var tab: LadybirdTab
    private lateinit var view: PageView
    private var hasSurface = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val engine = LadybirdEngine.start(this)
        tab = engine.createTab()
        tab.listener = object : LadybirdTab.Listener {
            override fun onStateChanged(state: LadybirdTab.State) {
                title = state.title.ifEmpty { state.url }
                Log.i(TAG, "Page: loading=${state.isLoading} back=${state.canGoBack} forward=${state.canGoForward}")
            }
        }

        view = PageView(this)
        view.holder.addCallback(this)
        setContentView(view)
        tab.load(urlToOpen())

        onBackInvokedDispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT) {
            if (tab.state.canGoBack) tab.goBack() else finish()
        }
    }

    override fun onDestroy() {
        tab.close()
        super.onDestroy()
    }

    // Only web pages: another application must not open the application's own files or internal pages.
    private fun urlToOpen(): String {
        val url = intent.getStringExtra(EXTRA_URL) ?: return DEFAULT_URL
        val scheme = Uri.parse(url).scheme?.lowercase()
        return if (scheme == "http" || scheme == "https") url else DEFAULT_URL
    }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        val density = resources.displayMetrics.density
        if (hasSurface) {
            tab.resizeSurface(width, height, density)
        } else {
            hasSurface = true
            tab.attachSurface(holder.surface, width, height, density)
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        hasSurface = false
        tab.detachSurface()
    }

    private inner class PageView(activity: Activity) : SurfaceView(activity) {
        init {
            isFocusable = true
            isFocusableInTouchMode = true
        }

        @SuppressLint("ClickableViewAccessibility") // The page handles its clicks itself.
        override fun onTouchEvent(event: MotionEvent): Boolean = tab.onTouchEvent(event)

        override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean = tab.onKeyEvent(event) || super.onKeyDown(keyCode, event)

        override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean = tab.onKeyEvent(event) || super.onKeyUp(keyCode, event)
    }

    private companion object {
        const val TAG = "LadybirdTest"
        const val EXTRA_URL = "url"
        const val DEFAULT_URL = "https://example.org"
    }
}
