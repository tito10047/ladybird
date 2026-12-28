/*
 * Copyright (c) 2026-present, TenLux.
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// The decoders of Android's MediaCodec, over the synchronous NDK API that the tenlux-mediacodec crate wraps (see
// vendor/README.txt). The crate configures the codec, feeds it and copies its pictures out as I420; the decoder here
// adapts that to the engine's decoder interface.

pub mod video_decoder;

use libmedia_rust::decoder_error::{DecoderError, DecoderErrorCategory};

fn decoder_error_category(category: tenlux_mediacodec::ErrorCategory) -> DecoderErrorCategory {
    use tenlux_mediacodec::ErrorCategory;
    match category {
        ErrorCategory::Unknown => DecoderErrorCategory::Unknown,
        ErrorCategory::NeedsMoreInput => DecoderErrorCategory::NeedsMoreInput,
        ErrorCategory::TryAgain => DecoderErrorCategory::TryAgain,
        ErrorCategory::EndOfStream => DecoderErrorCategory::EndOfStream,
        ErrorCategory::Memory => DecoderErrorCategory::Memory,
        ErrorCategory::Corrupted => DecoderErrorCategory::Corrupted,
        ErrorCategory::Invalid => DecoderErrorCategory::Invalid,
        ErrorCategory::NotImplemented => DecoderErrorCategory::NotImplemented,
        ErrorCategory::NeedsResubmission => DecoderErrorCategory::NeedsResubmission,
    }
}

pub fn decoder_error(error: tenlux_mediacodec::MediaCodecError) -> DecoderError {
    DecoderError::with_description(decoder_error_category(error.category()), error.to_string())
}
