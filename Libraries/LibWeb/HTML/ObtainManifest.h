/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/RefPtr.h>
#include <LibGC/Function.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Size.h>
#include <LibURL/URL.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/HTML/FetchedManifest.h>

namespace Web::HTML {

// Fetches the manifest of a top-level document through its manifest link, for the user agent to process it when it
// deems it necessary, such as when the user chooses to install the web application. On_complete runs once, with
// nothing if the document has no manifest link, or if the manifest could not be fetched.
WEB_API void obtain_the_manifest(DOM::Document&, GC::Ref<GC::Function<void(Optional<FetchedManifest>)>> on_complete);

// Fetches and decodes an image resource of the manifest of the document, such as one of its icons. An SVG image is
// rasterized at the given size. On_complete runs once, with nothing if the image could not be fetched or decoded.
WEB_API void fetch_a_manifest_image_resource(DOM::Document&, URL::URL const&, Gfx::IntSize, GC::Ref<GC::Function<void(RefPtr<Gfx::Bitmap const>)>> on_complete);

}
