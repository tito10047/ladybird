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
class LadybirdTab internal constructor(isPrivate: Boolean, private val onClose: (LadybirdTab) -> Unit) : AutoCloseable {
    /** What the page shows, as of the last report of the engine. */
    data class State(
        val url: String = "about:blank",
        val title: String = "",
        val isLoading: Boolean = false,
        val canGoBack: Boolean = false,
        val canGoForward: Boolean = false,
        /** How many things, such as images and scripts that the page still fetches, delay its load event. */
        val resourcesDelayingLoad: Int = 0,
        /** See [setDesktopMode]. */
        val isDesktopMode: Boolean = false,
    )

    /** The kind of soft keyboard that a field asks for, by the inputmode attribute or its type. */
    enum class InputMode {
        // Keep in the order of Web::HTML::InputMode.
        NONE,
        TEXT,
        TELEPHONE,
        URL,
        EMAIL,
        NUMERIC,
        DECIMAL,
        SEARCH,
    }

    /**
     * A field that takes text: its element in the page (or frame) that hosts it. Another value is another field, even
     * of the same kind; the same element keeps it while it has the focus and after it gets the focus back.
     */
    data class InputField(val pageId: Long, val elementId: Long)

    /**
     * What an input method needs to know of the focused field of the page, as of the last report of the engine.
     *
     * The positions are in UTF-16 code units, in the value of a form field or in the text node of the caret of an
     * editable element. [textBeforeCursor] and [textAfterCursor] are the text around the cursor, up to a limit.
     * A field without a selection API, such as a password, email or number field, reports no text and the positions 0
     * ([hasSurroundingText] is false).
     */
    data class InputMethodState(
        /** Something that takes text has the focus. */
        val isEnabled: Boolean = false,
        /** The field holds sensitive data, such as a password. */
        val isSensitive: Boolean = false,
        val inputMode: InputMode = InputMode.TEXT,
        /** Where the selection ends that the user moves, which is where the caret is. */
        val cursorPosition: Int = 0,
        /** Where the selection starts. */
        val anchorPosition: Int = 0,
        val textBeforeCursor: String = "",
        val textAfterCursor: String = "",
        /** The text and positions above describe the field. */
        val hasSurroundingText: Boolean = false,
        /** The focused field, `null` when nothing that takes text has the focus. */
        val field: InputField? = null,
    )

    /**
     * The icon of the page as PNG ([png], not to be modified), and where it came from ([url]; `null` for an icon that
     * did not come from a URL, such as one a script drew). Equal when the bytes and the URL are.
     */
    class Favicon(val png: ByteArray, val url: String?) {
        override fun equals(other: Any?): Boolean = other is Favicon && other.url == url && other.png.contentEquals(png)

        override fun hashCode(): Int = 31 * png.contentHashCode() + (url?.hashCode() ?: 0)

        override fun toString(): String = "Favicon(${png.size} bytes, url=$url)"
    }

    /** What the page tells the application. All methods are called on the main thread. */
    interface Listener {
        fun onStateChanged(state: State)

        fun onInputMethodStateChanged(state: InputMethodState) {}

        /** The user clicked a field that takes text, so the soft keyboard is to come up. */
        fun onSoftInputRequested() {}

        /** The page let a scroll gesture of the user scroll it, by a delta in surface pixels (positive: reading on). */
        fun onPageScrolled(deltaX: Float, deltaY: Float) {}

        /** The page got another icon, or has none (`null`), as when another page loads. */
        fun onFaviconChanged(favicon: Favicon?) {}
    }

    private val id = nextId.getAndIncrement()
    private var isClosed = false

    var state = State()
        private set

    var inputMethodState = InputMethodState()
        private set

    /** The icon of the page, as of the last report of the engine; `null` while it has none. */
    var favicon: Favicon? = null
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

    /**
     * Desktop mode: the page is laid out at least as wide as on a desktop (980 CSS pixels) and scaled down to fit. The
     * page reloads when the mode changes.
     *
     * FIXME: Send the user agent of a desktop browser too, which the engine has only for all tabs at once.
     */
    fun setDesktopMode(enabled: Boolean) = whileOpen { nativeSetDesktopMode(id, enabled) }

    /**
     * The page is on screen in [surface], [widthPx] by [heightPx] physical pixels at [density] pixels per CSS pixel.
     * Something else, such as the soft keyboard, covers [obscuredBottomPx] rows at the bottom of the surface, so the
     * page's viewport leaves them out.
     */
    fun attachSurface(surface: Surface, widthPx: Int, heightPx: Int, density: Float, obscuredBottomPx: Int = 0) = whileOpen {
        this.density = density
        nativeAttachSurface(id, surface, widthPx, heightPx, density, obscuredBottomPx)
    }

    /**
     * The surface changed size, or what covers it did. A soft keyboard is best given once it is all the way up, since
     * the page is laid out again on each change; the page then scrolls the caret of a focused field above it.
     */
    fun resizeSurface(widthPx: Int, heightPx: Int, density: Float, obscuredBottomPx: Int = 0) = whileOpen {
        this.density = density
        nativeResizeSurface(id, widthPx, heightPx, density, obscuredBottomPx)
    }

    /**
     * Presents the frame on display in the surface again, and returns once it is there (or after a short time, should the
     * engine be busy). After a resize, that frame may still be of the previous size.
     */
    fun redrawSurface() = whileOpen { nativeRedrawSurface(id) }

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

    /**
     * Sets the text that an input method composes (marked, or preedit, text), which replaces what it composed before.
     * Without a composition, the text goes where the selection is and starts one. Empty text ends the composition.
     */
    fun setMarkedText(text: String) = whileOpen { nativeSetMarkedText(id, text) }

    /**
     * Commits text of an input method, which ends the composition. The text replaces the composed text, or with a
     * [replacementLength] or [replacementStart] other than 0, the [replacementLength] code units that start
     * [replacementStart] code units after the start of the composed text, or after the caret where there is none.
     */
    fun commitText(text: String, replacementStart: Int = 0, replacementLength: Int = 0) = whileOpen {
        nativeCommitText(id, text, replacementStart, replacementLength)
    }

    /** Ends the composition of an input method, which leaves the composed text as it is. */
    fun finishComposingText() = whileOpen { nativeFinishComposingText(id) }

    override fun close() {
        if (isClosed) return
        isClosed = true
        listener = null
        tabs.remove(id)
        nativeClose(id)
        onClose(this)
    }

    private inline fun whileOpen(action: () -> Unit) {
        if (!isClosed) action()
    }

    private fun update(state: State) {
        if (isClosed || state == this.state) return
        this.state = state
        listener?.onStateChanged(state)
    }

    // NB: Each edit of an input method gets a report, even one that changes nothing, by which the input method knows
    //     that the engine has done it.
    private fun update(state: InputMethodState) {
        if (isClosed) return
        inputMethodState = state
        listener?.onInputMethodStateChanged(state)
    }

    private fun update(favicon: Favicon?) {
        if (isClosed || favicon == this.favicon) return
        this.favicon = favicon
        listener?.onFaviconChanged(favicon)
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
        private fun onNativeState(
            id: Long,
            url: String,
            title: String,
            isLoading: Boolean,
            canGoBack: Boolean,
            canGoForward: Boolean,
            resourcesDelayingLoad: Int,
            isDesktopMode: Boolean,
        ) {
            val state = State(url, title, isLoading, canGoBack, canGoForward, resourcesDelayingLoad, isDesktopMode)
            mainHandler.post { tabs[id]?.update(state) }
        }

        @JvmStatic
        @Suppress("unused") // Called from native code.
        private fun onNativeInputMethodState(
            id: Long,
            isEnabled: Boolean,
            isSensitive: Boolean,
            inputMode: Int,
            cursorPosition: Int,
            anchorPosition: Int,
            textBeforeCursor: String,
            textAfterCursor: String,
            hasSurroundingText: Boolean,
            hasField: Boolean,
            fieldPageId: Long,
            fieldElementId: Long,
        ) {
            val state = InputMethodState(
                isEnabled = isEnabled,
                isSensitive = isSensitive,
                inputMode = InputMode.entries.getOrElse(inputMode) { InputMode.TEXT },
                cursorPosition = cursorPosition,
                anchorPosition = anchorPosition,
                textBeforeCursor = textBeforeCursor,
                textAfterCursor = textAfterCursor,
                hasSurroundingText = hasSurroundingText,
                field = if (hasField) InputField(fieldPageId, fieldElementId) else null,
            )
            mainHandler.post { tabs[id]?.update(state) }
        }

        @JvmStatic
        @Suppress("unused") // Called from native code.
        private fun onNativeSoftInputRequest(id: Long) {
            mainHandler.post { tabs[id]?.let { tab -> if (!tab.isClosed) tab.listener?.onSoftInputRequested() } }
        }

        @JvmStatic
        @Suppress("unused") // Called from native code.
        private fun onNativePageScroll(id: Long, deltaX: Float, deltaY: Float) {
            mainHandler.post { tabs[id]?.let { tab -> if (!tab.isClosed) tab.listener?.onPageScrolled(deltaX, deltaY) } }
        }

        @JvmStatic
        @Suppress("unused") // Called from native code.
        private fun onNativeFavicon(id: Long, png: ByteArray?, url: String?) {
            val favicon = png?.let { Favicon(it, url) }
            mainHandler.post { tabs[id]?.update(favicon) }
        }

        @JvmStatic private external fun nativeCreate(id: Long, isPrivate: Boolean)
        @JvmStatic private external fun nativeClose(id: Long)
        @JvmStatic private external fun nativeLoad(id: Long, url: String)
        @JvmStatic private external fun nativeNavigate(id: Long, action: Int)
        @JvmStatic private external fun nativeSetDesktopMode(id: Long, enabled: Boolean)
        @JvmStatic private external fun nativeAttachSurface(id: Long, surface: Surface, width: Int, height: Int, density: Float, obscuredBottom: Int)
        @JvmStatic private external fun nativeResizeSurface(id: Long, width: Int, height: Int, density: Float, obscuredBottom: Int)
        @JvmStatic private external fun nativeRedrawSurface(id: Long)
        @JvmStatic private external fun nativeDetachSurface(id: Long)
        @JvmStatic private external fun nativeTap(id: Long, x: Int, y: Int)
        @JvmStatic private external fun nativeScroll(id: Long, x: Int, y: Int, deltaX: Float, deltaY: Float, phase: Int)
        @JvmStatic private external fun nativeKey(id: Long, keyCode: Int, codePoint: Int, isDown: Boolean)
        @JvmStatic private external fun nativeSetMarkedText(id: Long, text: String)
        @JvmStatic private external fun nativeCommitText(id: Long, text: String, replacementStart: Int, replacementLength: Int)
        @JvmStatic private external fun nativeFinishComposingText(id: Long)
    }
}
