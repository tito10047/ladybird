/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.app.Service
import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Message
import android.os.Messenger
import android.os.ParcelFileDescriptor
import android.os.Process
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

/**
 * A process of its own for one helper of the engine (WebContent, RequestServer, ...).
 *
 * Android does not let an application run executables of its own, so each helper is a library, which this service
 * loads. The UI process binds the service and sends it one launch message ([HelperLauncher]) with what the helper would
 * have been started with: its arguments, environment and the descriptors it inherits. The helper runs on a thread of
 * the service, and the process ends when the helper does, when the UI asks it to ([MSG_EXIT]), or when the UI unbinds it.
 */
abstract class HelperService(private val library: String, private val sandboxPolicy: Int) : Service() {
    private val launched = AtomicBoolean(false)

    override fun onBind(intent: Intent): IBinder =
        Messenger(Handler(Looper.getMainLooper()) { message ->
            when (message.what) {
                MSG_LAUNCH -> launch(message)
                // The UI stops the helper and waits for the process to be gone before it reuses the service.
                MSG_EXIT -> Process.killProcess(Process.myPid())
            }
            true
        }).binder

    override fun onUnbind(intent: Intent): Boolean {
        // The UI is done with the helper. It runs nothing else, so the process goes with it.
        Process.killProcess(Process.myPid())
        return false
    }

    private fun launch(message: Message) {
        // A helper runs once per process, as an executable would.
        if (!launched.compareAndSet(false, true)) {
            Log.w(TAG, "Ignoring a second launch of $library")
            return
        }
        val data: Bundle = message.data
        data.classLoader = ParcelFileDescriptor::class.java.classLoader
        val arguments = data.getStringArray(KEY_ARGUMENTS)
        val environment = data.getStringArray(KEY_ENVIRONMENT)
        val handleNames = data.getStringArray(KEY_HANDLE_NAMES)
        val handleKinds = data.getIntArray(KEY_HANDLE_KINDS)
        val handles = data.getParcelableArray(KEY_HANDLES, ParcelFileDescriptor::class.java)
        if (arguments == null || environment == null || handleNames == null || handleKinds == null || handles == null) {
            Log.e(TAG, "The launch message of $library is incomplete")
            Process.killProcess(Process.myPid())
            return
        }
        val descriptors = IntArray(handles.size) { handles[it].detachFd() }

        Thread(null, {
            System.loadLibrary(library)
            val exitCode = nativeRunHelper(arguments, environment, handleNames, handleKinds, descriptors, sandboxPolicy)
            if (exitCode != 0) Log.w(TAG, "$library exited with $exitCode")
            Process.killProcess(Process.myPid())
        }, library, HELPER_STACK_SIZE).start()
    }

    private external fun nativeRunHelper(
        arguments: Array<String>,
        environment: Array<String>,
        handleNames: Array<String>,
        handleKinds: IntArray,
        handles: IntArray,
        sandboxPolicy: Int,
    ): Int

    internal companion object {
        private const val TAG = "Ladybird"

        const val MSG_LAUNCH = 1
        const val MSG_EXIT = 2

        const val KEY_ARGUMENTS = "arguments"
        const val KEY_ENVIRONMENT = "environment"
        const val KEY_HANDLE_NAMES = "handle_names"
        const val KEY_HANDLE_KINDS = "handle_kinds"
        const val KEY_HANDLES = "handles"

        // Keep in sync with HelperServiceMain.cpp.
        const val SANDBOX_HELPER = 0
        const val SANDBOX_RENDERER = 1

        // The stack that the main thread of an executable has.
        private const val HELPER_STACK_SIZE = 8L * 1024 * 1024
    }
}

// The helpers that run in isolated processes (decisions of the application): a process of their own with a user ID of
// their own and no permissions. Android starts a new process for each instance that HelperLauncher binds.
class WebContentService : HelperService("ladybird-render", SANDBOX_RENDERER)
class ImageDecoderService : HelperService("ladybird-image", SANDBOX_HELPER)

// The helpers that need the application's permissions (the network) or the GPU run as the application. Android has one
// process per declared service of these, so there are as many as the engine may run at once.
abstract class RequestServerService : HelperService("ladybird-net", SANDBOX_HELPER)
class RequestServerService0 : RequestServerService()
class RequestServerService1 : RequestServerService()
class RequestServerService2 : RequestServerService()
class RequestServerService3 : RequestServerService()

abstract class CompositorService : HelperService("ladybird-gpu", SANDBOX_HELPER)
class CompositorService0 : CompositorService()
class CompositorService1 : CompositorService()
