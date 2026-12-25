/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <LibURL/URL.h>
#include <LibWebCommon/Export.h>

namespace Web::HTML {

// What processing the manifest of a document takes, which the user agent fetched through the document's manifest link.
// https://html.spec.whatwg.org/multipage/links.html#link-type-manifest
struct WEBCOMMON_API FetchedManifest {
    URL::URL document_url;
    URL::URL manifest_url;
    ByteBuffer body_bytes;
};

}

#include <LibWebCommon/HTML/FetchedManifestCodecs.h>
