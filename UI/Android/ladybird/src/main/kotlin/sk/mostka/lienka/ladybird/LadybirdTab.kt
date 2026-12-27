/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.hypot

/**
 * One page of the engine. All methods are to be called on the main thread, and the [listener] is called on it.
 *
 * The page draws itself into the [Surface] that [attachSurface] gives it, until [detachSurface]. Without a surface the
 * page counts as hidden.
 */
class LadybirdTab internal constructor(isPrivate: Boolean) : AutoCloseable {
    /** What the page shows, as of the last report of the engine. */
    data class State(
        val url: String = "about:blank",
        val title: String = "",
        val isLoading: Boolean = false,
        val canGoBack: Boolean = false,
        val canGoForward: Boolean = false,
    )

    fun interface Listener {
        fun onStateChanged(state: State)
    }

    private val id = nextId.getAndIncrement()
    private var isClosed = false

    var state = State()
        private set

    var listener: Listener? = null

    init {
        tabs[id] = this
        nativeCreate(id, isPrivate)
    }

    /** Navigates to an absolute URL. */
    fun load(url: String) = whileOpen { nativeLoad(id, url) }

    fun goBack() = whileOpen { nativeNavigate(id, NAVIGATE_BACK) }

    fun goForward() = whileOpen { nativeNavigate(id, NAVIGATE_FORWARD) }

    fun reload() = whileOpen { nativeNavigate(id, NAVIGATE_RELOAD) }

    fun stop() = whileOpen { nativeNavigate(id, NAVIGATE_STOP) }

    /** The page is on screen in [surface], [widthPx] by [heightPx] physical pixels at [density] pixels per CSS pixel. */
    fun attachSurface(surface: Surface, widthPx: Int, heightPx: Int, density: Float) = whileOpen {
        this.density = density
        nativeAttachSurface(id, surface, widthPx, heightPx, density)
    }

    fun resizeSurface(widthPx: Int, heightPx: Int, density: Float) = whileOpen {
        this.density = density
        nativeResizeSurface(id, widthPx, heightPx, density)
    }

    /** Returns once the engine no longer draws into the surface, which may then go away. */
    fun detachSurface() = whileOpen { nativeDetachSurface(id) }

    private var density = 1f
    private var touchStart: Pair<Float, Float>? = null
    private var lastTouch: Pair<Float, Float>? = null
    private var isScrolling = false

    /**
     * Touch on the page, in surface pixels. A finger that moves scrolls the page, and one that does not clicks.
     *
     * FIXME: Give the page touch events (Pointer Events) and let it cancel the scroll, and scroll on with momentum.
     */
    fun onTouchEvent(event: MotionEvent): Boolean {
        if (isClosed) return false
        val x = event.x
        val y = event.y
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                touchStart = x to y
                lastTouch = x to y
                isScrolling = false
            }
            MotionEvent.ACTION_MOVE -> {
                val start = touchStart ?: return true
                val last = lastTouch ?: return true
                if (!isScrolling && hypot(x - start.first, y - start.second) > TOUCH_SLOP_DP * density)
                    isScrolling = true
                if (isScrolling) {
                    nativeScroll(id, x.toInt(), y.toInt(), last.first - x, last.second - y, SCROLL_ONGOING)
                    lastTouch = x to y
                }
            }
            MotionEvent.ACTION_UP -> {
                if (isScrolling) {
                    nativeScroll(id, x.toInt(), y.toInt(), 0f, 0f, SCROLL_ENDED)
                } else if (touchStart != null) {
                    nativeTap(id, x.toInt(), y.toInt())
                }
                touchStart = null
                lastTouch = null
                isScrolling = false
            }
            MotionEvent.ACTION_CANCEL -> {
                if (isScrolling) nativeScroll(id, x.toInt(), y.toInt(), 0f, 0f, SCROLL_ENDED)
                touchStart = null
                lastTouch = null
                isScrolling = false
            }
        }
        return true
    }

    /** A key of a hardware keyboard. */
    fun onKeyEvent(event: KeyEvent): Boolean {
        if (isClosed) return false
        val isDown = when (event.action) {
            KeyEvent.ACTION_DOWN -> true
            KeyEvent.ACTION_UP -> false
            else -> return false
        }
        nativeKey(id, event.keyCode, event.unicodeChar, isDown)
        return true
    }

    /** Text that the soft keyboard typed. */
    fun commitText(text: CharSequence) = whileOpen {
        text.codePoints().forEach { codePoint ->
            nativeKey(id, KeyEvent.KEYCODE_UNKNOWN, codePoint, true)
            nativeKey(id, KeyEvent.KEYCODE_UNKNOWN, codePoint, false)
        }
    }

    override fun close() {
        if (isClosed) return
        isClosed = true
        listener = null
        tabs.remove(id)
        nativeClose(id)
    }

    private inline fun whileOpen(action: () -> Unit) {
        if (!isClosed) action()
    }

    private fun update(state: State) {
        if (isClosed || state == this.state) return
        this.state = state
        listener?.onStateChanged(state)
    }

    companion object {
        private const val NAVIGATE_BACK = 0
        private const val NAVIGATE_FORWARD = 1
        private const val NAVIGATE_RELOAD = 2
        private const val NAVIGATE_STOP = 3
        private const val SCROLL_ONGOING = 0
        private const val SCROLL_ENDED = 1
        private const val TOUCH_SLOP_DP = 8f

        private val nextId = AtomicLong(1)
        private val tabs = mutableMapOf<Long, LadybirdTab>()
        private val mainHandler = Handler(Looper.getMainLooper())

        // The engine reports on its own thread.
        @JvmStatic
        @Suppress("unused") // Called from native code.
        private fun onNativeState(id: Long, url: String, title: String, isLoading: Boolean, canGoBack: Boolean, canGoForward: Boolean) {
            val state = State(url, title, isLoading, canGoBack, canGoForward)
            mainHandler.post { tabs[id]?.update(state) }
        }

        @JvmStatic private external fun nativeCreate(id: Long, isPrivate: Boolean)
        @JvmStatic private external fun nativeClose(id: Long)
        @JvmStatic private external fun nativeLoad(id: Long, url: String)
        @JvmStatic private external fun nativeNavigate(id: Long, action: Int)
        @JvmStatic private external fun nativeAttachSurface(id: Long, surface: Surface, width: Int, height: Int, density: Float)
        @JvmStatic private external fun nativeResizeSurface(id: Long, width: Int, height: Int, density: Float)
        @JvmStatic private external fun nativeDetachSurface(id: Long)
        @JvmStatic private external fun nativeTap(id: Long, x: Int, y: Int)
        @JvmStatic private external fun nativeScroll(id: Long, x: Int, y: Int, deltaX: Float, deltaY: Float, phase: Int)
        @JvmStatic private external fun nativeKey(id: Long, keyCode: Int, codePoint: Int, isDown: Boolean)
    }
}
