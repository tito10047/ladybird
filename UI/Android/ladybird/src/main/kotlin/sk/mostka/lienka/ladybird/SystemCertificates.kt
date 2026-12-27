/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

package sk.mostka.lienka.ladybird

import android.util.Base64
import java.io.File
import java.security.KeyStore
import java.security.cert.X509Certificate

/**
 * The certificate authorities that Android trusts, as a PEM bundle for the engine (RequestServer --certificate).
 *
 * They come from Android's own trust store (the "AndroidCAStore" key store), which holds the authorities of the system,
 * as updated with the system, without those that the user turned off in the settings. Authorities that the user or an
 * administrator installed are left out, as Android leaves them out for applications that do not opt into them.
 */
internal object SystemCertificates {
    private const val SYSTEM_ALIAS_PREFIX = "system:"

    fun writeBundle(file: File) {
        val store = KeyStore.getInstance("AndroidCAStore")
        store.load(null)
        val bundle = StringBuilder()
        for (alias in store.aliases()) {
            if (!alias.startsWith(SYSTEM_ALIAS_PREFIX)) continue
            val certificate = store.getCertificate(alias) as? X509Certificate ?: continue
            bundle.append("-----BEGIN CERTIFICATE-----\n")
            bundle.append(Base64.encodeToString(certificate.encoded, Base64.DEFAULT))
            bundle.append("-----END CERTIFICATE-----\n")
        }

        // The bundle is replaced whole, so that the engine never reads half of one.
        file.parentFile?.mkdirs()
        val temporary = File(file.path + ".new")
        temporary.writeText(bundle.toString())
        if (!temporary.renameTo(file)) throw java.io.IOException("Could not replace $file")
    }
}
