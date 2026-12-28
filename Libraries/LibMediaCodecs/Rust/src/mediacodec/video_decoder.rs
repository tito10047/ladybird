/*
 * Copyright (c) 2026-present, TenLux.
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// Decodes video with Android's MediaCodec, which uses the hardware decoder of the device where it has one. The
// VideoDecoderServer hosts it: MediaCodec reaches the codec services of the system over Binder, which an isolated
// process (the MediaServer's) may not use.
//
// The codec runs in its synchronous mode with input and output in byte buffers. The tenlux-mediacodec crate provides
// the pieces: the NDK handles, the configuration records turned into the codec-specific data that MediaCodec takes,
// and the copy of a picture out of the codec's layout into I420. MediaCodec carries each frame's timestamp to the
// picture decoded from it, so the decoder hands it a key in place of the timestamp, as the FFmpeg decoders do, and
// keeps the frame's timing and metadata under that key.

use crate::ffi::VideoFramePool;
use crate::ffmpeg::video_frames_awaiting_output::{Frame, VideoFramesAwaitingOutput};
use crate::mediacodec::decoder_error;
use crate::video_bitstream_analysis::VideoBitstreamAnalysis;
use ak::time::Duration;
use libmedia_rust::codec_id::CodecID;
use libmedia_rust::codec_parameters::ParsedCodec;
use libmedia_rust::codecs::h264;
use libmedia_rust::codecs::h265::{self, BaseLayerRestriction};
use libmedia_rust::codecs::vp9;
use libmedia_rust::coded_frame::CodedFrame;
use libmedia_rust::color::color_metadata::ColorMetadata;
use libmedia_rust::decoder_capabilities::DecoderCapabilities;
use libmedia_rust::decoder_error::{DecoderError, DecoderErrorCategory, DecoderErrorOr};
use libmedia_rust::gfx::{IntSize, Size};
use libmedia_rust::subsampling::Subsampling;
use libmedia_rust::video_bitstream_metadata::VideoBitstreamMetadata;
use libmedia_rust::video_decoder::{DecodeCompletedCallback, DecodeIntent, StorageFreedCallback, VideoDecoder};
use libmedia_rust::video_frame::VideoFrame;
use libmedia_rust::video_frame_metadata::frame_plane_layout;
use libmedia_rust::video_frame_pool::VideoFrameStorage;
use std::collections::VecDeque;
use std::sync::Arc;
use tenlux_mediacodec::ffi::{
    BUFFER_FLAG_CODEC_CONFIG, BUFFER_FLAG_END_OF_STREAM, BUFFER_FLAG_KEY_FRAME, Codec, Format, OutputEvent,
};
use tenlux_mediacodec::video_pixels::{I420PlaneLayout, OutputLayout, copy_output_to_i420};
use tenlux_mediacodec::{
    ErrorCategory, MediaCodecError, VideoCodec, VideoConfig, frame_nal_units, parse_video_configuration,
    video_configure_plan, vp9_configuration_from_keyframe,
};

const ANNEX_B_START_CODE: [u8; 4] = [0, 0, 0, 1];

// How long a frame waits for the codec to take it, in slices between which the decoder takes the pictures that are
// ready, so that the codec can go on. A codec that takes nothing for the whole time is broken.
const INPUT_WAIT_SLICE_MICROSECONDS: i64 = 5_000;
const INPUT_WAIT_SLICES: u32 = 400;
// How long the end of the stream waits for the codec to put out the last pictures.
const END_OF_STREAM_WAIT_SLICE_MICROSECONDS: i64 = 10_000;
const END_OF_STREAM_WAIT_SLICES: u32 = 300;

// The codecs that the decoder takes. MediaCodec has more (AV1, VP8), which stay with the software decoders until they
// are tried on devices.
fn core_codec(codec_id: CodecID) -> Option<VideoCodec> {
    match codec_id {
        CodecID::H264 => Some(VideoCodec::H264),
        CodecID::H265 => Some(VideoCodec::H265),
        CodecID::VP9 => Some(VideoCodec::Vp9),
        _ => None,
    }
}

fn mime_type(codec: VideoCodec) -> &'static str {
    match codec {
        VideoCodec::H264 => tenlux_mediacodec::MIME_AVC,
        VideoCodec::H265 => tenlux_mediacodec::MIME_HEVC,
        VideoCodec::Vp9 => tenlux_mediacodec::MIME_VP9,
        VideoCodec::Vp8 => tenlux_mediacodec::MIME_VP8,
        VideoCodec::Av1 => tenlux_mediacodec::MIME_AV1,
        VideoCodec::H263 => tenlux_mediacodec::MIME_H263,
        VideoCodec::Mpeg4 => tenlux_mediacodec::MIME_MPEG4,
    }
}

// Pictures are copied out as 8-bit 4:2:0, so streams of other formats are left to other decoders. A codec without
// parameters may still turn out to be one of those, which the first frame then shows.
fn is_8_bit_4_2_0(codec: &ParsedCodec) -> bool {
    match codec.codec_id() {
        CodecID::H264 => codec.h264_parameters().is_none_or(|parameters| {
            matches!(
                parameters.profile(),
                Some(h264::Profile::Baseline | h264::Profile::Main | h264::Profile::Extended | h264::Profile::High)
            )
        }),
        CodecID::H265 => codec
            .h265_parameters()
            .is_none_or(|parameters| parameters.profile() == Some(h265::Profile::Main)),
        CodecID::VP9 => codec.vp9_parameters().is_none_or(|parameters| {
            parameters.bit_depth == 8 && parameters.color_parameters.subsampling == Subsampling::yuv420()
        }),
        _ => false,
    }
}

fn create_codec(config: &VideoConfig) -> tenlux_mediacodec::Result<Codec> {
    let plan = video_configure_plan(config)?;
    let mut codec = Codec::create_decoder(&plan.mime)?;
    let mut format = Format::new()?;
    plan.write_to(&mut format)?;
    codec.configure(&format)?;
    codec.start()?;
    Ok(codec)
}

fn output_layout(format: &Format, config: &VideoConfig) -> tenlux_mediacodec::Result<OutputLayout> {
    let dimension = |key: &str| format.get_i32(key).and_then(|value| u32::try_from(value).ok());
    let Some(color_format) = format.get_i32("color-format") else {
        return Err(MediaCodecError::not_implemented(
            "MediaCodec output format does not state a color format",
        ));
    };
    OutputLayout::from_format_values(
        dimension("width").unwrap_or(config.display_size.width()),
        dimension("height").unwrap_or(config.display_size.height()),
        dimension("stride"),
        dimension("slice-height"),
        format.get_i32("crop-left"),
        format.get_i32("crop-top"),
        format.get_i32("crop-right"),
        format.get_i32("crop-bottom"),
        color_format,
    )
}

// The size of a picture's buffer with full planes: the chroma follows the luma's slice height, and is as many rows as
// half of it.
fn full_slices_size(layout: &OutputLayout) -> Option<usize> {
    let luma = layout.stride.checked_mul(layout.slice_height)?;
    let chroma_rows = layout.slice_height.div_ceil(2);
    let chroma = if layout.color_format.is_planar() {
        layout.stride.div_ceil(2).checked_mul(chroma_rows)?.checked_mul(2)?
    } else {
        layout.stride.checked_mul(chroma_rows)?
    };
    luma.checked_add(chroma)
}

// Some decoders (Exynos' VP9 one, for one) report a slice height above the picture's height, and end the buffer after
// the chroma rows of the picture rather than those of the slice. The copy wants the whole slices, so such a buffer is
// copied into one with zeros where the rows it lacks would be; only the picture's own rows are read from it.
fn padded_to_full_slices<'a>(
    source: &'a [u8],
    layout: &OutputLayout,
    padded: &'a mut Vec<u8>,
) -> tenlux_mediacodec::Result<&'a [u8]> {
    let Some(full_size) = full_slices_size(layout) else {
        return Err(MediaCodecError::corrupted("MediaCodec output size overflowed"));
    };
    if source.len() >= full_size {
        return Ok(source);
    }
    padded.clear();
    padded
        .try_reserve_exact(full_size)
        .map_err(|_| MediaCodecError::memory("Failed to allocate a padded picture"))?;
    padded.extend_from_slice(source);
    padded.resize(full_size, 0);
    Ok(padded)
}

fn slot_layout(width: u32, height: u32) -> tenlux_mediacodec::Result<I420PlaneLayout> {
    let (Ok(width), Ok(height)) = (i32::try_from(width), i32::try_from(height)) else {
        return Err(MediaCodecError::corrupted("MediaCodec output a picture that is too large"));
    };
    let layout = frame_plane_layout(IntSize::new(width, height), 8, Subsampling::yuv420(), false)
        .map_err(|error| MediaCodecError::corrupted(format!("Failed to compute video frame plane layout: {error}")))?;
    Ok(I420PlaneLayout {
        y_size: layout.y_size,
        u_offset: layout.u_offset,
        u_size: layout.u_size,
        v_offset: layout.v_offset,
        v_size: layout.v_size,
        total_byte_count: layout.total_byte_count,
    })
}

// A picture that the codec put out, copied out of its buffer so that the codec can reuse that.
struct DecodedPicture {
    key: i64,
    width: u32,
    height: u32,
    pixels: Vec<u8>,
}

pub struct MediaCodecVideoDecoder {
    name: String,
    codec_id: CodecID,
    core_codec: VideoCodec,
    // VP9 has no configuration record, so its codec is created from the first keyframe.
    codec: Option<Codec>,
    config: Option<VideoConfig>,
    // MediaCodec is given the codec-specific data again after a flush, before the next frame.
    needs_codec_specific_data: bool,
    output_layout: Option<OutputLayout>,
    // The codec announced a new output format, which output_layout is to be computed from.
    output_format_changed: bool,
    end_of_stream_requested: bool,
    end_of_stream_queued: bool,
    end_of_stream_received: bool,
    frame_pool: VideoFramePool,
    frames_awaiting_output: VideoFramesAwaitingOutput,
    bitstream_analysis: VideoBitstreamAnalysis,
    decoded_pictures: VecDeque<DecodedPicture>,
    // The Annex B form of the current frame, kept to reuse its memory.
    annex_b_frame: Vec<u8>,
    // A picture whose buffer ends before its last slice rows, as padded_to_full_slices() makes it.
    padded_output: Vec<u8>,
}

impl MediaCodecVideoDecoder {
    pub fn capabilities(codec: &ParsedCodec) -> Option<DecoderCapabilities> {
        let core_codec = core_codec(codec.codec_id())?;
        if !is_8_bit_4_2_0(codec) {
            return None;
        }
        // NB: This creates a codec, so the crate remembers the codecs that it found.
        if !tenlux_mediacodec::decoder_is_available(mime_type(core_codec)) {
            return None;
        }
        Some(DecoderCapabilities {
            smooth: true,
            power_efficient: true,
        })
    }

    pub fn try_create(codec_id: CodecID, codec_initialization_data: &[u8]) -> DecoderErrorOr<Box<dyn VideoDecoder>> {
        Ok(Box::new(Self::try_create_decoder(codec_id, codec_initialization_data)?))
    }

    fn try_create_decoder(codec_id: CodecID, codec_initialization_data: &[u8]) -> DecoderErrorOr<Self> {
        let Some(core_codec) = core_codec(codec_id) else {
            return Err(DecoderError::format(
                DecoderErrorCategory::NotImplemented,
                format_args!("MediaCodec has no decoder for codec {codec_id}"),
            ));
        };

        // MediaCodec decodes the base layer of a layered H.265 stream, so it is given only that, as FFmpeg is when
        // it does not decode alpha layers.
        let restricts_to_base_layer = codec_id == CodecID::H265;
        let mut configuration = codec_initialization_data;
        let mut restricted_configuration = None;
        if restricts_to_base_layer {
            restricted_configuration = libmedia_rust::decoder_try_alloc!(
                BaseLayerRestriction::default().restricted_configuration(codec_initialization_data)
            );
        }
        if let Some(restricted_configuration) = &restricted_configuration {
            configuration = restricted_configuration;
        }

        let mut codec = None;
        let mut config = None;
        if core_codec != VideoCodec::Vp9 {
            let parsed_config = parse_video_configuration(core_codec, configuration).map_err(decoder_error)?;
            codec = Some(create_codec(&parsed_config).map_err(decoder_error)?);
            config = Some(parsed_config);
        }

        let frame_pool = match VideoFramePool::create() {
            Ok(frame_pool) => frame_pool,
            Err(error) => {
                return Err(DecoderError::format(
                    DecoderErrorCategory::Memory,
                    format_args!("Failed to create a video frame pool: {error}"),
                ));
            }
        };
        let bitstream_analysis =
            VideoBitstreamAnalysis::new(codec_id, codec_initialization_data, restricts_to_base_layer)?;
        Ok(Self {
            name: format!("MediaCodec {codec_id}"),
            codec_id,
            core_codec,
            codec,
            config,
            needs_codec_specific_data: false,
            output_layout: None,
            output_format_changed: false,
            end_of_stream_requested: false,
            end_of_stream_queued: false,
            end_of_stream_received: false,
            frame_pool,
            frames_awaiting_output: VideoFramesAwaitingOutput::default(),
            bitstream_analysis,
            decoded_pictures: VecDeque::new(),
            annex_b_frame: Vec::new(),
            padded_output: Vec::new(),
        })
    }

    // Starts a codec for a new configuration. The pictures of the old one are dropped with it.
    fn install_config(&mut self, config: VideoConfig) -> tenlux_mediacodec::Result<()> {
        let codec = create_codec(&config)?;
        self.codec = Some(codec);
        self.config = Some(config);
        self.needs_codec_specific_data = false;
        self.output_layout = None;
        self.output_format_changed = false;
        self.end_of_stream_requested = false;
        self.end_of_stream_queued = false;
        self.end_of_stream_received = false;
        self.decoded_pictures.clear();
        Ok(())
    }

    // MediaCodec takes H.264 and H.265 access units in Annex B form, with a start code before each NAL unit.
    // Containers store them with the length of each NAL unit before it instead.
    fn prepare_annex_b_frame(&mut self, data: &[u8]) -> tenlux_mediacodec::Result<()> {
        let nal_unit_length_size = self.config.as_ref().map_or(4, |config| config.nal_unit_length_size);
        let nal_units = frame_nal_units(self.core_codec, data, nal_unit_length_size)?;
        self.annex_b_frame.clear();
        for nal_unit in nal_units {
            self.annex_b_frame.extend_from_slice(&ANNEX_B_START_CODE);
            self.annex_b_frame.extend_from_slice(nal_unit);
        }
        Ok(())
    }

    // Hands the codec one buffer, taking the pictures that are ready while it has no room.
    fn queue_input(&mut self, data: &[u8], key: i64, flags: u32) -> tenlux_mediacodec::Result<()> {
        let presentation_time = u64::try_from(key).unwrap_or(0);
        for _ in 0..INPUT_WAIT_SLICES {
            let Some(codec) = self.codec.as_mut() else {
                return Err(MediaCodecError::invalid("The codec is not configured"));
            };
            if let Some(buffer) = codec.dequeue_input_buffer(INPUT_WAIT_SLICE_MICROSECONDS)? {
                return buffer.queue_data(data, presentation_time, flags);
            }
            self.take_ready_pictures(0)?;
        }
        Err(MediaCodecError::with_description(
            ErrorCategory::Unknown,
            "MediaCodec took no input for two seconds",
        ))
    }

    fn queue_end_of_stream(&mut self) -> tenlux_mediacodec::Result<()> {
        let Some(codec) = self.codec.as_mut() else {
            self.end_of_stream_received = true;
            return Ok(());
        };
        if let Some(buffer) = codec.dequeue_input_buffer(0)? {
            buffer.queue(0, 0, BUFFER_FLAG_END_OF_STREAM)?;
            self.end_of_stream_queued = true;
        }
        Ok(())
    }

    // Copies the pictures that the codec has ready out of its buffers, waiting up to the timeout for the first.
    fn take_ready_pictures(&mut self, timeout_microseconds: i64) -> tenlux_mediacodec::Result<usize> {
        let mut taken: usize = 0;
        let mut timeout = timeout_microseconds;
        loop {
            let Some(codec) = self.codec.as_mut() else {
                return Ok(taken);
            };
            // The output format describes the pictures only once the codec announced it; before that, it is the format
            // that the codec was configured with, which has no color format or layout of the codec's own.
            if self.output_format_changed {
                let format = codec.output_format()?;
                let Some(config) = self.config.as_ref() else {
                    return Err(MediaCodecError::invalid("The codec is not configured"));
                };
                self.output_layout = Some(output_layout(&format, config)?);
                self.output_format_changed = false;
            }
            let buffer = match codec.dequeue_output_buffer(timeout)? {
                OutputEvent::TryAgain => return Ok(taken),
                OutputEvent::OutputBuffersChanged => continue,
                // NB: The format is read on the next turn, as the event borrows the codec until then.
                OutputEvent::OutputFormatChanged => {
                    self.output_format_changed = true;
                    continue;
                }
                OutputEvent::Buffer(buffer) => buffer,
            };
            timeout = 0;

            let info = buffer.info();
            if info.is_end_of_stream() {
                buffer.release(false)?;
                self.end_of_stream_received = true;
                return Ok(taken);
            }
            if info.is_codec_config() || info.is_partial_frame() || info.size() == 0 {
                buffer.release(false)?;
                continue;
            }

            // MediaCodec announces the format before the first picture of a codec, and keeps it over a flush.
            let Some(layout) = self.output_layout else {
                buffer.release(false)?;
                return Err(MediaCodecError::invalid("MediaCodec put out a picture before its format"));
            };
            // The picture is copied out in the layout of a slot of the frame pool, whose planes start aligned.
            let plane_layout = slot_layout(layout.width, layout.height)?;
            let mut pixels = Vec::new();
            pixels
                .try_reserve_exact(plane_layout.total_byte_count)
                .map_err(|_| MediaCodecError::memory("Failed to allocate a decoded picture"))?;
            pixels.resize(plane_layout.total_byte_count, 0);
            let capacity = pixels.len();
            // The buffer goes back to the codec even if the copy fails.
            let source = padded_to_full_slices(buffer.data(), &layout, &mut self.padded_output);
            let copy_result = source.and_then(|source| {
                copy_output_to_i420(source, &layout, &plane_layout, capacity, |offset, row| {
                    if let Some(destination) = offset.checked_add(row.len()).and_then(|end| pixels.get_mut(offset..end)) {
                        destination.copy_from_slice(row);
                    }
                })
            });
            let release_result = buffer.release(false);
            copy_result?;
            release_result?;

            self.decoded_pictures.push_back(DecodedPicture {
                key: info.presentation_time_us(),
                width: layout.width,
                height: layout.height,
                pixels,
            });
            taken = taken.saturating_add(1);
        }
    }

    // Copies the next decoded picture whose frame is to be output into a slot of the frame pool.
    fn output_decoded_picture(
        &mut self,
        container_color_metadata: &ColorMetadata,
    ) -> DecoderErrorOr<Option<Arc<VideoFrame>>> {
        while let Some(picture) = self.decoded_pictures.front() {
            let byte_count = picture.pixels.len();
            let Some(mut slot) = self.frame_pool.try_acquire(byte_count) else {
                return Err(DecoderError::with_description(
                    DecoderErrorCategory::TryAgain,
                    "Every video frame slot is held elsewhere",
                ));
            };
            if byte_count > slot.size() {
                return Err(DecoderError::with_description(
                    DecoderErrorCategory::Memory,
                    "Video frame format does not fit its buffer",
                ));
            }

            let Some(picture) = self.decoded_pictures.pop_front() else {
                break;
            };
            let Some(frame) = self.frames_awaiting_output.take(picture.key) else {
                continue;
            };
            if frame.intent == DecodeIntent::Reference {
                continue;
            }
            slot.copy_from(0, &picture.pixels);
            let size = Size::<u32>::new(picture.width, picture.height);
            return Ok(Some(Arc::new(Self::video_frame(
                &frame,
                size,
                container_color_metadata,
                slot.into_storage(),
            ))));
        }
        Ok(None)
    }

    fn video_frame(
        frame: &Frame,
        size: Size<u32>,
        container_color_metadata: &ColorMetadata,
        storage: Arc<VideoFrameStorage>,
    ) -> VideoFrame {
        let mut color_metadata = *container_color_metadata;
        color_metadata.adopt_specified_values(&frame.high_dynamic_range_metadata);
        VideoFrame::new(
            frame.timestamp,
            frame.duration,
            size,
            8,
            Subsampling::yuv420(),
            color_metadata,
            storage,
            None,
        )
    }

    fn receive_frame(
        &mut self,
        coded_frame: &CodedFrame,
        bitstream_metadata: &VideoBitstreamMetadata,
        intent: DecodeIntent,
    ) -> DecoderErrorOr<()> {
        match self.core_codec {
            // A VP9 codec is configured from the keyframe that starts the stream.
            VideoCodec::Vp9 => {
                if self.codec.is_none() {
                    let config = vp9_configuration_from_keyframe(coded_frame.data()).map_err(decoder_error)?;
                    self.install_config(config).map_err(decoder_error)?;
                }
            }
            _ => {
                if let Some(configuration) = coded_frame.new_codec_configuration()
                    && !configuration.is_empty()
                {
                    let config = parse_video_configuration(self.core_codec, configuration).map_err(decoder_error)?;
                    self.install_config(config).map_err(decoder_error)?;
                    self.frames_awaiting_output.flush();
                }
            }
        }

        if self.needs_codec_specific_data {
            let codec_specific_data = self.config.as_ref().map(|config| config.csd.clone()).unwrap_or_default();
            for buffer in &codec_specific_data {
                self.queue_input(buffer, 0, BUFFER_FLAG_CODEC_CONFIG).map_err(decoder_error)?;
            }
            self.needs_codec_specific_data = false;
        }

        let mut pictures_output_for_frame = 1;
        if self.codec_id == CodecID::VP9 {
            pictures_output_for_frame = vp9::shown_frame_count(coded_frame.data());
        }
        let key = self
            .frames_awaiting_output
            .add(coded_frame, bitstream_metadata, intent, pictures_output_for_frame)?;
        let Ok(key) = i64::try_from(key) else {
            return Err(DecoderError::with_description(
                DecoderErrorCategory::Unknown,
                "The decoder ran out of frame keys",
            ));
        };

        let flags = if coded_frame.is_keyframe() { BUFFER_FLAG_KEY_FRAME } else { 0 };
        if self.core_codec == VideoCodec::Vp9 {
            return self.queue_input(coded_frame.data(), key, flags).map_err(decoder_error);
        }
        self.prepare_annex_b_frame(coded_frame.data()).map_err(decoder_error)?;
        let frame = std::mem::take(&mut self.annex_b_frame);
        let result = self.queue_input(&frame, key, flags);
        self.annex_b_frame = frame;
        result.map_err(decoder_error)
    }
}

impl VideoDecoder for MediaCodecVideoDecoder {
    fn set_storage_freed_callback(&mut self, callback: Option<StorageFreedCallback>) {
        self.frame_pool.set_slot_freed_callback(callback);
    }

    // Decodes complete before the calls that start them return.
    fn set_decode_completed_callback(&mut self, _: Option<DecodeCompletedCallback>) {}

    fn has_any_decode_in_progress(&self) -> bool {
        false
    }

    fn restricts_to_base_layer(&self) -> bool {
        self.bitstream_analysis.restricts_to_base_layer()
    }

    fn receive_coded_data(&mut self, coded_frame: &CodedFrame, intent: DecodeIntent) -> DecoderErrorOr<()> {
        let analyzed_frame = self.bitstream_analysis.analyze(coded_frame)?;
        let frame_to_send = analyzed_frame.restricted_frame.as_ref().unwrap_or(coded_frame);
        self.receive_analyzed_coded_data(frame_to_send, &analyzed_frame.bitstream_metadata, intent)
    }

    fn receive_analyzed_coded_data(
        &mut self,
        coded_frame: &CodedFrame,
        bitstream_metadata: &VideoBitstreamMetadata,
        intent: DecodeIntent,
    ) -> DecoderErrorOr<()> {
        if coded_frame.codec_id() != self.codec_id {
            return Err(DecoderError::with_description(
                DecoderErrorCategory::Invalid,
                "The coded frame is not of the decoder's codec",
            ));
        }
        if self.end_of_stream_requested {
            return Err(DecoderError::with_description(
                DecoderErrorCategory::Invalid,
                "The decoder was given a frame after the end of the stream",
            ));
        }
        self.receive_frame(coded_frame, bitstream_metadata, intent)
    }

    fn signal_end_of_stream(&mut self) {
        self.end_of_stream_requested = true;
    }

    fn take_next_output(
        &mut self,
        container_color_metadata: &ColorMetadata,
        _target: Option<Duration>,
    ) -> DecoderErrorOr<Arc<VideoFrame>> {
        if let Some(frame) = self.output_decoded_picture(container_color_metadata)? {
            return Ok(frame);
        }
        if self.end_of_stream_requested {
            // The last pictures come out once the codec has seen the end of the stream, which only waiting shows.
            for _ in 0..END_OF_STREAM_WAIT_SLICES {
                if self.end_of_stream_received {
                    break;
                }
                if !self.end_of_stream_queued {
                    self.queue_end_of_stream().map_err(decoder_error)?;
                }
                let taken = self
                    .take_ready_pictures(END_OF_STREAM_WAIT_SLICE_MICROSECONDS)
                    .map_err(decoder_error)?;
                if taken > 0 {
                    break;
                }
            }
        } else {
            self.take_ready_pictures(0).map_err(decoder_error)?;
        }
        if let Some(frame) = self.output_decoded_picture(container_color_metadata)? {
            return Ok(frame);
        }
        if self.end_of_stream_requested {
            return Err(DecoderError::with_description(
                DecoderErrorCategory::EndOfStream,
                "MediaCodec decoder has been flushed",
            ));
        }
        Err(DecoderError::with_description(
            DecoderErrorCategory::NeedsMoreInput,
            "MediaCodec decoder has no frames available, send more input",
        ))
    }

    fn flush(&mut self) {
        self.bitstream_analysis.forget_stream();
        if let Some(codec) = self.codec.as_mut() {
            if let Err(error) = codec.flush() {
                ak::warnln!("MediaCodec: Flushing the decoder failed: {error}");
            }
            self.needs_codec_specific_data = true;
        }
        // NB: The layout stays, as a flushed codec puts out pictures in the format that it announced before.
        self.end_of_stream_requested = false;
        self.end_of_stream_queued = false;
        self.end_of_stream_received = false;
        self.frames_awaiting_output.flush();
        self.decoded_pictures.clear();
    }

    fn name(&self) -> String {
        self.name.clone()
    }
}

impl Drop for MediaCodecVideoDecoder {
    fn drop(&mut self) {
        self.frame_pool.shed_storage();
    }
}
