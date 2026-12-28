/*
 * Copyright (c) 2023, Andrew Kaster <akaster@serenityos.org>
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.content.Context
import android.os.Looper
import java.io.File

/**
 * The Ladybird engine of the process. Start it once with [start], off the main thread, then open pages with [createTab]
 * on the main thread.
 *
 * The engine runs on a thread of its own; the methods of this class and of [LadybirdTab] only queue work for it and
 * return at once. Its helpers (WebContent, RequestServer, ImageDecoder, Compositor) run in services of the application,
 * which the library's manifest declares.
 */
class LadybirdEngine private constructor() : AutoCloseable {
    // NB: All methods are to be called on the main thread.
    private val tabs = mutableSetOf<LadybirdTab>()
    private var isClosed = false

    /** Opens an empty page. A private tab keeps its cookies, storage and cache in memory, apart from other tabs. */
    fun createTab(isPrivate: Boolean = false): LadybirdTab {
        check(!isClosed) { "The Ladybird engine has stopped" }
        return LadybirdTab(isPrivate, onClose = tabs::remove).also { tabs += it }
    }

    /**
     * Closes the tabs and stops the engine, with its helpers. Returns once the engine has stopped, or after a few
     * seconds should it hang. The engine does not start again in the same process: [start] throws after this.
     */
    override fun close() {
        if (isClosed) return
        isClosed = true
        tabs.toList().forEach(LadybirdTab::close)
        nativeStop()
    }

    companion object {
        @Volatile
        private var instance: LadybirdEngine? = null

        /**
         * Starts the engine, or gives the one that runs already. Throws if it cannot start, or if it has stopped.
         *
         * Blocks until the engine runs, which takes a while (it installs its resources, opens the profile and starts its
         * first helpers), so it must not be called on the main thread. Calls from several threads start one engine.
         */
        @JvmStatic
        @Synchronized
        fun start(context: Context): LadybirdEngine {
            check(Looper.myLooper() != Looper.getMainLooper()) { "The Ladybird engine must not be started on the main thread" }
            instance?.let { engine ->
                check(!engine.isClosed) { "The Ladybird engine has stopped, and does not start again in the same process" }
                return engine
            }

            System.loadLibrary("ladybird")
            val application = context.applicationContext

            // Where the browser's files are, as on Linux: <directory>/share/Lagom next to <directory>/bin.
            val installation = ResourceInstaller.install(application)

            // The profile (cookies, history, settings) stays in the application's internal storage, which no other
            // application and no backup reads (the library's manifest turns backups off).
            val profile = File(application.filesDir, "ladybird-profile")
            val cache = File(application.cacheDir, "ladybird")
            val runtime = File(application.noBackupFilesDir, "ladybird-runtime")
            val temporary = File(cache, "tmp")
            for (directory in listOf(profile, cache, runtime, temporary)) directory.mkdirs()
            runtime.setReadable(false, false)
            runtime.setReadable(true, true)

            val certificates = File(application.noBackupFilesDir, "ladybird-ca-certificates.pem")
            SystemCertificates.writeBundle(certificates)

            val environment = arrayOf(
                "HOME=${profile.path}",
                "XDG_CONFIG_HOME=${profile.path}/config",
                "XDG_DATA_HOME=${profile.path}/data",
                "XDG_CACHE_HOME=${cache.path}",
                "XDG_RUNTIME_DIR=${runtime.path}",
                "TMPDIR=${temporary.path}",
            )
            val launcher = HelperLauncher(application)
            val arguments = arrayOf(
                "ladybird",
                // The page's frames are copied from memory into the surface of the tab (WebViewImplementationNative).
                "--force-cpu-painting",
                // The helpers get the sandbox of the Android port instead (HelperServiceMain.cpp), since the one of
                // Linux would stop the Android runtime that runs in their processes.
                "--disable-sandbox",
                "--certificate=${certificates.path}",
                "--max-site-request-servers=${launcher.siteRequestServersPerSession}",
            )

            if (!nativeStart(launcher, File(installation, "bin").path, environment, arguments))
                throw IllegalStateException("The Ladybird engine did not start")
            return LadybirdEngine().also { instance = it }
        }

        @JvmStatic
        private external fun nativeStop()

        @JvmStatic
        private external fun nativeStart(
            launcher: HelperLauncher,
            binaryDirectory: String,
            environment: Array<String>,
            arguments: Array<String>,
        ): Boolean
    }
}
