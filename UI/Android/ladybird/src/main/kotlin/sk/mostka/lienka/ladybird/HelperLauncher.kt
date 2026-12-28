/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Message
import android.os.Messenger
import android.os.ParcelFileDescriptor
import android.util.Log
import java.util.concurrent.Executor

/**
 * Starts the helpers of the engine as services of the application (see [HelperService]).
 *
 * The engine calls [launch] and [terminate] on its own thread; everything else, the binding of the services included,
 * happens on a thread of the launcher. Not on the main thread: the engine waits for a helper it has just launched (a
 * synchronous IPC message to the new RequestServer as it starts, for one), and the main thread may be busy, or may
 * itself be waiting for the engine. Each helper has an identifier from the engine, which stands in for its process ID
 * there. When a helper's process ends, the engine hears of it through [nativeHelperDidExit], as it would hear of a child
 * process that exited.
 *
 * Based on the helper launcher of the Android port by TenLux (BSD-2-Clause).
 */
internal class HelperLauncher(context: Context) {
    private val context = context.applicationContext

    // NB: The launcher lives for as long as the process does (the engine keeps it), and so does its thread.
    private val thread = HandlerThread("LadybirdHelpers").apply { start() }
    private val handler = Handler(thread.looper)
    private val executor = Executor { handler.post(it) }

    // The services of each kind of helper, by the name that LibWebView gives the helper.
    private class HelperKind(val services: List<Class<out HelperService>>) {
        // Isolated services can run any number of instances, each in a process of its own.
        var isIsolated = false
        val busy = mutableSetOf<Class<out HelperService>>()
    }

    private val kinds = mapOf(
        "ladybird-render" to HelperKind(listOf(WebContentService::class.java)),
        "ladybird-image" to HelperKind(listOf(ImageDecoderService::class.java)),
        "ladybird-media" to HelperKind(listOf(MediaServerService::class.java)),
        "ladybird-net" to HelperKind(
            listOf(
                RequestServerService0::class.java,
                RequestServerService1::class.java,
                RequestServerService2::class.java,
                RequestServerService3::class.java,
            ),
        ),
        "ladybird-gpu" to HelperKind(listOf(CompositorService0::class.java, CompositorService1::class.java)),
        "ladybird-video" to HelperKind(
            listOf(
                VideoDecoderServerService0::class.java,
                VideoDecoderServerService1::class.java,
                VideoDecoderServerService2::class.java,
                VideoDecoderServerService3::class.java,
                VideoDecoderServerService4::class.java,
            ),
        ),
        "ladybird-audio" to HelperKind(
            listOf(
                AudioServerService0::class.java,
                AudioServerService1::class.java,
                AudioServerService2::class.java,
                AudioServerService3::class.java,
            ),
        ),
    )

    /**
     * How many RequestServers of sites (`--max-site-request-servers`) each browsing session may have, so that those of
     * both sessions (normal and private) and the RequestServer of each session fit into the services of RequestServer.
     * LibWebView starts one for each site otherwise, and a load fails once the services run out
     * ("RequestServer is currently unavailable"); beyond the limit, sites share the RequestServer of their session.
     */
    val siteRequestServersPerSession: Int
        get() = (kinds.getValue("ladybird-net").services.size - BROWSING_SESSIONS) / BROWSING_SESSIONS

    private inner class Helper(
        val id: Long,
        val kind: HelperKind,
        val service: Class<out HelperService>,
        val launchData: Bundle,
        val handles: List<ParcelFileDescriptor>,
    ) : ServiceConnection {
        var isBound = false
        var hasExited = false
        private var messenger: Messenger? = null
        private var isTerminating = false

        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            val message = Message.obtain(null, HelperService.MSG_LAUNCH)
            message.data = launchData
            try {
                messenger = Messenger(binder).also { it.send(message) }
            } catch (exception: Exception) {
                Log.e(TAG, "Could not launch the helper in ${service.simpleName}", exception)
                exit()
            } finally {
                // The service has its own copies of the descriptors now.
                closeHandles()
            }
        }

        override fun onServiceDisconnected(name: ComponentName) {
            // The helper's process ended.
            exit()
        }

        // Asks the helper's process to end, and reports the exit once it is gone, so that a service of a kind with
        // slots is only bound again for a new process. Unbinding also ends it, which is the way out for a helper that
        // does not answer, or has not connected yet.
        fun terminate() {
            if (hasExited || isTerminating) return
            isTerminating = true
            val messenger = messenger
            if (messenger == null || runCatching { messenger.send(Message.obtain(null, HelperService.MSG_EXIT)) }.isFailure) {
                exit()
                return
            }
            handler.postDelayed({ exit() }, TERMINATION_TIMEOUT_MS)
        }

        override fun onBindingDied(name: ComponentName) {
            exit()
        }

        override fun onNullBinding(name: ComponentName) {
            exit()
        }

        fun closeHandles() {
            for (handle in handles) {
                try {
                    handle.close()
                } catch (_: java.io.IOException) {
                    // Nothing to do about a descriptor that cannot be closed.
                }
            }
        }

        fun exit() {
            if (hasExited) return
            hasExited = true
            closeHandles()
            if (isBound) {
                isBound = false
                context.unbindService(this)
            }
            kind.busy.remove(service)
            helpers.remove(id)
            nativeHelperDidExit(id)
        }
    }

    private val helpers = mutableMapOf<Long, Helper>()

    init {
        val packageManager = context.packageManager
        for (kind in kinds.values) {
            val info = packageManager.getServiceInfo(ComponentName(context, kind.services.first()), PackageManager.ComponentInfoFlags.of(0))
            kind.isIsolated = info.flags and ServiceInfo.FLAG_ISOLATED_PROCESS != 0
        }
    }

    /** Called by the engine on its thread. Owns the descriptors in [handles] from here on. */
    @Suppress("unused") // Called from native code.
    fun launch(
        processName: String,
        helperId: Long,
        arguments: Array<String>,
        environment: Array<String>,
        handleNames: Array<String>,
        handleKinds: IntArray,
        handles: IntArray,
    ): Boolean {
        val descriptors = handles.map { ParcelFileDescriptor.adoptFd(it) }
        val kind = kinds[processName]
        if (kind == null) {
            Log.w(TAG, "No service runs the helper $processName")
            descriptors.forEach { it.close() }
            return false
        }
        val launchData = Bundle().apply {
            putStringArray(HelperService.KEY_ARGUMENTS, arguments)
            putStringArray(HelperService.KEY_ENVIRONMENT, environment)
            putStringArray(HelperService.KEY_HANDLE_NAMES, handleNames)
            putIntArray(HelperService.KEY_HANDLE_KINDS, handleKinds)
            putParcelableArray(HelperService.KEY_HANDLES, descriptors.toTypedArray())
        }
        handler.post { bind(helperId, kind, launchData, descriptors) }
        return true
    }

    /** Called by the engine on its thread. */
    @Suppress("unused") // Called from native code.
    fun terminate(helperId: Long) {
        handler.post { helpers[helperId]?.terminate() }
    }

    private fun bind(helperId: Long, kind: HelperKind, launchData: Bundle, handles: List<ParcelFileDescriptor>) {
        val service = if (kind.isIsolated) kind.services.first() else kind.services.firstOrNull { it !in kind.busy }
        if (service == null) {
            Log.e(TAG, "All services for ${kind.services.first().simpleName} are busy")
            handles.forEach { it.close() }
            nativeHelperDidExit(helperId)
            return
        }

        val helper = Helper(helperId, kind, service, launchData, handles)
        val intent = Intent(context, service)
        val flags = Context.BIND_AUTO_CREATE
        val isBound = if (kind.isIsolated) {
            context.bindIsolatedService(intent, flags, "helper$helperId", executor, helper)
        } else {
            context.bindService(intent, flags, executor, helper)
        }
        if (!isBound) {
            Log.e(TAG, "Could not bind ${service.simpleName}")
            context.unbindService(helper)
            helper.closeHandles()
            nativeHelperDidExit(helperId)
            return
        }
        helper.isBound = true
        if (!kind.isIsolated) kind.busy.add(service)
        helpers[helperId] = helper
    }

    private external fun nativeHelperDidExit(helperId: Long)

    private companion object {
        const val TAG = "Ladybird"

        // The normal browsing session and the private one, each with RequestServers of its own.
        const val BROWSING_SESSIONS = 2

        const val TERMINATION_TIMEOUT_MS = 5_000L
    }
}
