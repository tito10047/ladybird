/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <LibCore/ImmutableBytes.h>
#include <LibFetch/Fetch/Infrastructure/HTTP/Requests.h>
#include <LibFetch/HTML/PotentialCORSRequest.h>
#include <LibGC/Heap.h>
#include <LibGC/Root.h>
#include <LibHTTP/HeaderList.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/Fetch/Fetching/Fetching.h>
#include <LibWeb/Fetch/Infrastructure/FetchAlgorithms.h>
#include <LibWeb/Fetch/Infrastructure/FetchController.h>
#include <LibWeb/Fetch/Infrastructure/HTTP/ResponseView.h>
#include <LibWeb/HTML/AttributeNames.h>
#include <LibWeb/HTML/CORSSettingAttribute.h>
#include <LibWeb/HTML/DecodedImageData.h>
#include <LibWeb/HTML/HTMLLinkElement.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/Navigable.h>
#include <LibWeb/HTML/ObtainManifest.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/Page/Page.h>
#include <LibWeb/Platform/ImageCodecPlugin.h>
#include <LibWeb/SVG/SVGDecodedImageData.h>
#include <LibWebCommon/Fetch/Infrastructure/HTTP/MIME.h>
#include <LibWebCommon/Fetch/Infrastructure/HTTP/Statuses.h>
#include <LibWebCommon/Infra/CharacterTypes.h>
#include <LibWebCommon/ReferrerPolicy/ReferrerPolicy.h>

namespace Web::HTML {

// NB: A fetch ends either with its response or with its stopping, such as when its document is aborted or destroyed.
//     Whichever comes first answers the caller, so that a caller never waits for an answer that does not come.
template<typename T>
static GC::Ref<GC::Function<void(T)>> answer_once(GC::Ref<GC::Function<void(T)>> on_complete)
{
    return GC::create_function(GC::Heap::the(), GC::captures(on_complete, false), [](GC::Ref<GC::Function<void(T)>>& on_complete, bool& answered, T result) {
        if (exchange(answered, true))
            return;
        on_complete->function()(move(result));
    });
}

static void answer_when_stopped(Fetch::Infrastructure::FetchController& controller, auto answer)
{
    controller.set_stop_steps(GC::create_function(GC::Heap::the(), GC::captures(answer), [](auto& answer) {
        answer->function()({});
    }));
}

// NB: A manifest is a small JSON file (Chrome refuses those over 1 MiB too), and an icon of one is drawn at a launcher's
//     size. Larger ones are refused rather than handed over, so that a page cannot make the UI hold its bytes or pixels.
static constexpr size_t maximum_manifest_size = 1 * MiB;
static constexpr size_t maximum_manifest_image_resource_size = 8 * MiB;
static constexpr int maximum_manifest_image_resource_side = 2048;

static bool has_manifest_keyword(HTMLLinkElement const& link)
{
    auto rel = link.rel().to_utf8();
    for (auto keyword : rel.bytes_as_string_view().split_view_if([](char c) { return Infra::is_ascii_whitespace(c); })) {
        if (keyword.equals_ignoring_ascii_case("manifest"sv))
            return true;
    }
    return false;
}

// https://html.spec.whatwg.org/multipage/links.html#link-type-manifest
void obtain_the_manifest(DOM::Document& document, GC::Ref<GC::Function<void(Optional<FetchedManifest>)>> on_complete)
{
    auto answer = answer_once(on_complete);

    // Only the first link element in tree order whose rel attribute contains the token manifest may be used.
    GC::Ptr<HTMLLinkElement> manifest_link;
    document.for_each_in_subtree_of_type<HTMLLinkElement>([&](HTMLLinkElement& link) {
        if (!has_manifest_keyword(link))
            return TraversalDecision::Continue;
        manifest_link = link;
        return TraversalDecision::Break;
    });
    if (!manifest_link) {
        answer->function()({});
        return;
    }
    auto& link = *manifest_link;

    // https://html.spec.whatwg.org/multipage/semantics.html#fetch-and-process-the-linked-resource
    // NB: The steps below are those of the default fetch and process the linked resource, with the linked resource fetch
    //     setup steps and the processing of the manifest keyword.
    // https://html.spec.whatwg.org/multipage/semantics.html#default-fetch-and-process-the-linked-resource
    // NB: A link whose href attribute is absent or empty links to no resource.
    auto href = link.href();
    if (href.is_empty()) {
        answer->function()({});
        return;
    }

    // 1. Let options be the result of creating link options from el.
    // 2. Let request be the result of creating a link request given options.
    // https://html.spec.whatwg.org/multipage/semantics.html#create-a-link-request
    // 2. Let url be the result of encoding-parsing a URL given options's href, relative to options's base URL.
    auto url = document.encoding_parse_url(href);

    // 3. If url is failure, then return null.
    // 3. If request is null, then return.
    if (!url.has_value()) {
        answer->function()({});
        return;
    }

    // 4. Let request be the result of creating a potential-CORS request given url, options's destination, and options's
    //    crossorigin.
    auto crossorigin_attribute = link.attribute(AttributeNames::crossorigin);
    auto crossorigin = cors_setting_attribute_from_keyword(crossorigin_attribute.map([](auto const& value) { return value.utf16_view(); }));
    auto request = create_potential_CORS_request(*url, {}, crossorigin);

    // FIXME: 5. Set request's policy container to options's policy container.
    // FIXME: 6. Set request's integrity metadata to options's integrity.
    // FIXME: 7. Set request's cryptographic nonce metadata to options's cryptographic nonce metadata.

    // 8. Set request's referrer policy to options's referrer policy.
    request->set_referrer_policy(ReferrerPolicy::from_string(link.attribute(AttributeNames::referrerpolicy).value_or({})).value_or(ReferrerPolicy::ReferrerPolicy::EmptyString));

    // 9. Set request's client to options's environment.
    request->set_client(document.relevant_settings_object().address());

    // 4. Run the linked resource fetch setup steps, given el and request. If the result is false, then return.
    // https://html.spec.whatwg.org/multipage/links.html#link-type-manifest:linked-resource-fetch-setup-steps
    {
        // 1. Let navigable be el's node navigable.
        auto navigable = link.navigable();

        // 2. If navigable is null, then return false.
        // 3. If navigable is not a top-level traversable, then return false.
        if (!navigable || !navigable->is_top_level_traversable()) {
            answer->function()({});
            return;
        }

        // 4. Set request's initiator to "manifest".
        request->set_initiator(Fetch::Infrastructure::Request::Initiator::Manifest);

        // 5. Set request's destination to "manifest".
        request->set_destination(Fetch::Infrastructure::Request::Destination::Manifest);

        // 6. Set request's mode to "cors".
        request->set_mode(Fetch::Infrastructure::Request::Mode::CORS);

        // 7. Set request's credentials mode to the CORS settings attribute credentials mode for el's crossorigin content
        //    attribute.
        request->set_credentials_mode(cors_settings_attribute_credentials_mode(crossorigin));

        // AD-HOC: The manifest of a page does not prompt the end user for credentials.
        request->set_prompts_for_credentials(false);

        // 8. Return true.
    }

    // 5. Set request's initiator type to "css" if el's rel attribute contains the keyword stylesheet; "link" otherwise.
    request->set_initiator_type(Fetch::Infrastructure::Request::InitiatorType::Link);

    // 6. Fetch request with processResponseConsumeBody set to the following steps given response response and null,
    //    failure, or a byte sequence bodyBytes:
    Fetch::Infrastructure::FetchAlgorithms::Input algorithms { Fetch::Engine::BodyIntent::ConsumeForCallback };
    algorithms.process_response_consume_body = GC::create_function(GC::Heap::the(), GC::captures(document, answer), [](auto& document, auto& answer, GC::Ref<Fetch::Infrastructure::ResponseView> response, Fetch::Infrastructure::FetchAlgorithms::BodyBytes body_bytes) {
        // 1. Let success be true.
        // 2. If either of the following conditions are met:
        //    - bodyBytes is null or failure; or
        //    - response's status is not an ok status,
        //    then set success to false.
        // NB: A response of a request whose mode is "cors" is never opaque, so its status and its headers are its own.
        if (response->is_network_error() || !body_bytes.has<Core::ImmutableBytes>() || !Fetch::Infrastructure::is_ok_status(response->status())) {
            answer->function()({});
            return;
        }

        // AD-HOC: A manifest larger than any real one is refused.
        if (body_bytes.get<Core::ImmutableBytes>().size() > maximum_manifest_size) {
            answer->function()({});
            return;
        }

        // FIXME: 3. Otherwise, wait for the link resource's critical subresources to finish loading.

        // 4. Process the linked resource given el, success, response, and bodyBytes.
        // https://html.spec.whatwg.org/multipage/links.html#link-type-manifest:process-the-linked-resource
        // 1. If response's Content-Type metadata is not a JSON MIME type, then set success to false.
        auto mime_type = Fetch::Infrastructure::extract_mime_type(response->header_list());
        if (!mime_type.has_value() || !mime_type->is_json()) {
            answer->function()({});
            return;
        }

        // 2. If success is true:
        auto bytes = ByteBuffer::copy(body_bytes.get<Core::ImmutableBytes>().bytes());
        if (bytes.is_error()) {
            answer->function()({});
            return;
        }

        // 1. Let document URL be el's node document's URL.
        // 2. Let manifest URL be response's URL.
        auto manifest_url = response->url();
        if (!manifest_url.has_value()) {
            answer->function()({});
            return;
        }

        // FIXME: 3. Let client be el's node document's relevant settings object.
        // 4. Process the manifest given document URL, manifest URL, bodyBytes, and client.
        // NB: The user agent processes the manifest, so it is handed over to it here.
        answer->function()(FetchedManifest {
            .document_url = document.url(),
            .manifest_url = *manifest_url,
            .body_bytes = bytes.release_value(),
        });
    });

    auto controller = Fetch::Fetching::fetch(document.relevant_settings_object(), request, Fetch::Infrastructure::FetchAlgorithms::create(move(algorithms)));
    answer_when_stopped(*controller, answer);
}

static void decode_manifest_image_resource(DOM::Document& document, URL::URL const& url, Optional<MimeSniff::MimeType> const& mime_type, ReadonlyBytes bytes, Gfx::IntSize size, GC::Ref<GC::Function<void(RefPtr<Gfx::Bitmap const>)>> answer)
{
    // NB: Like a favicon, an SVG image is rasterized in the page's preferred color scheme, at the size its user needs.
    auto is_svg_image = (mime_type.has_value() && mime_type->essence() == "image/svg+xml"sv) || url.basename().ends_with(".svg"sv);
    if (is_svg_image) {
        SVG::decode_svg_image(document.page(), url, bytes)
            ->when_resolved([document = GC::Root { document }, answer = GC::Root { answer }, size](auto& image_data) {
                auto frame = image_data->vector_frame(size, document->page().preferred_color_scheme());
                answer->function()(frame.has_value() ? frame->bitmap_sharing_pixels() : nullptr);
            })
            .when_rejected([answer = GC::Root { answer }](Error&) {
                answer->function()(nullptr);
            });
        return;
    }

    auto on_resolved = [answer = GC::Root { answer }](Platform::DecodedImage& decoded_image) -> ErrorOr<void> {
        // NB: Only the first frame is used, so an animation the decoder opened is stopped right away.
        if (decoded_image.session_id != 0)
            Platform::ImageCodecPlugin::the().stop_animation_decode(decoded_image.session_id);
        // AD-HOC: A raster image larger than a launcher ever needs is refused (the decoders reduce only JPEG to the size asked
        //         for), so that its pixels are not handed over.
        RefPtr<Gfx::Bitmap const> bitmap = decoded_image.frames.is_empty() ? nullptr : decoded_image.frames.first().bitmap;
        if (bitmap && (bitmap->width() > maximum_manifest_image_resource_side || bitmap->height() > maximum_manifest_image_resource_side))
            bitmap = nullptr;
        answer->function()(move(bitmap));
        return {};
    };
    auto on_rejected = [answer = GC::Root { answer }](Error&) {
        answer->function()(nullptr);
    };
    (void)Platform::ImageCodecPlugin::the().decode_image(bytes, size, move(on_resolved), move(on_rejected));
}

// https://www.w3.org/TR/appmanifest/#fetching-image-resources
void fetch_a_manifest_image_resource(DOM::Document& document, URL::URL const& url, Gfx::IntSize size, GC::Ref<GC::Function<void(RefPtr<Gfx::Bitmap const>)>> on_complete)
{
    auto answer = answer_once(on_complete);

    // 1. If manifest's client is null, return null.
    // NB: The manifest's client is the relevant settings object of the document that linked to it.
    if (!document.is_fully_active()) {
        answer->function()(nullptr);
        return;
    }

    // 2. Let request be a new request.
    auto request = Fetch::Infrastructure::Request::create();

    // 3. Set request's URL to image's src.
    request->set_url(url);

    // 4. Set request's destination to "image".
    request->set_destination(Fetch::Infrastructure::Request::Destination::Image);

    // 5. Set request's client to manifest's client.
    request->set_client(document.relevant_settings_object().address());

    // NB: The request keeps its default mode "no-cors" and credentials mode "same-origin", as the specification gives it
    //     no others. That is also what the manifest is fetched with, unless the manifest link asks for credentials with
    //     its crossorigin attribute, which does not extend to the images of the manifest.

    // AD-HOC: An image of the manifest of a page does not prompt the end user for credentials.
    request->set_prompts_for_credentials(false);

    // 6. Return the result of fetching an image resource with image and request.
    // NB: The image is decoded as an image of the page would be, from its unsafe response, as for a favicon.
    Fetch::Infrastructure::FetchAlgorithms::Input algorithms { Fetch::Engine::BodyIntent::ConsumeForCallback };
    algorithms.process_response_consume_body = GC::create_function(GC::Heap::the(), GC::captures(document, answer, url, size.width(), size.height()), [](auto& document, auto& answer, auto& url, auto& width, auto& height, GC::Ref<Fetch::Infrastructure::ResponseView> response, Fetch::Infrastructure::FetchAlgorithms::BodyBytes body_bytes) {
        if (response->is_network_error() || !body_bytes.has<Core::ImmutableBytes>()) {
            answer->function()(nullptr);
            return;
        }
        auto unsafe_response = response->unsafe_response();
        if (!Fetch::Infrastructure::is_ok_status(unsafe_response->status())) {
            answer->function()(nullptr);
            return;
        }
        if (body_bytes.get<Core::ImmutableBytes>().size() > maximum_manifest_image_resource_size) {
            answer->function()(nullptr);
            return;
        }
        auto mime_type = Fetch::Infrastructure::extract_mime_type(unsafe_response->header_list());
        auto response_url = unsafe_response->url().value_or(url);
        decode_manifest_image_resource(document, response_url, mime_type, body_bytes.get<Core::ImmutableBytes>().bytes(), { width, height }, answer);
    });

    auto controller = Fetch::Fetching::fetch(document.relevant_settings_object(), request, Fetch::Infrastructure::FetchAlgorithms::create(move(algorithms)));
    answer_when_stopped(*controller, answer);
}

}
