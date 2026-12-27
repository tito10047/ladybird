/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.content.Context
import java.io.File
import java.io.IOException
import java.util.zip.ZipInputStream

/**
 * Unpacks the browser's resources (fonts, icons, themes, internal pages) from the APK into the application's own
 * files, where the engine reads them as it does on Linux: `<directory>/share/Lagom`, with `<directory>/bin` standing
 * in for the directory of the executable.
 *
 * Every update of the application unpacks them anew, so no resource of an older version is left behind.
 */
internal object ResourceInstaller {
    private const val ASSET = "ladybird-resources.zip"

    fun install(context: Context): File {
        val directory = File(context.filesDir, "ladybird")
        val resources = File(directory, "share/Lagom")
        val stamp = File(directory, "installed-version")
        val version = installedVersion(context)
        if (stamp.isFile && stamp.readText() == version && resources.isDirectory) return directory

        directory.deleteRecursively()
        if (!resources.mkdirs()) throw IOException("Could not create $resources")
        val root = resources.canonicalFile
        context.assets.open(ASSET).use { input ->
            ZipInputStream(input).use { zip ->
                while (true) {
                    val entry = zip.nextEntry ?: break
                    val target = File(root, entry.name).canonicalFile
                    // NB: The archive comes from our own build, but no entry may leave the directory anyway.
                    if (!target.path.startsWith(root.path + File.separator) && target != root)
                        throw IOException("The resource archive has an entry outside of its directory: ${entry.name}")
                    if (entry.isDirectory) {
                        target.mkdirs()
                    } else {
                        target.parentFile?.mkdirs()
                        target.outputStream().use { zip.copyTo(it) }
                    }
                }
            }
        }
        stamp.writeText(version)
        return directory
    }

    private fun installedVersion(context: Context): String {
        val info = context.packageManager.getPackageInfo(context.packageName, 0)
        return "${info.longVersionCode}-${info.lastUpdateTime}"
    }
}
