// SPDX-License-Identifier: Apache-2.0
//! Minimal C ABI over the pinned `truehd` crate for OpenObjectAudio.
//!
//! The shim drives the crate's extractor, parser and decoder for one requested
//! presentation, keeps the accepted-sample timeline the way the crate's
//! `StreamDecoder` does, and hands each access unit over with its native PCM,
//! channel labels and the raw OAMD evolution payloads (payload ID 11). The
//! crate's own parse of each payload is exposed beside the raw bytes so the
//! C++ adapter can compare it with OpenObjectAudio's independent OAMD parser.
//!
//! Every entry point catches panics: a panic in the crate on hostile input is
//! reported as `OOA_TRUEHD_PANIC` and makes the decoder failed until reset.

use std::collections::VecDeque;
use std::panic::{AssertUnwindSafe, catch_unwind};

use truehd::process::MAX_PRESENTATIONS;
use truehd::process::decode::{DecodedAccessUnit, Decoder};
use truehd::process::extract::Extractor;
use truehd::process::parse::Parser;
use truehd::structs::channel::ChannelLabel;
use truehd::structs::oamd::ObjectAudioMetadataPayload;
use truehd::utils::errors::ExtractError;

pub const OOA_TRUEHD_OK: i32 = 0;
pub const OOA_TRUEHD_NEED_INPUT: i32 = 1;
pub const OOA_TRUEHD_INVALID_ARGUMENT: i32 = -1;
pub const OOA_TRUEHD_CORRUPT: i32 = -2;
pub const OOA_TRUEHD_TRUNCATED: i32 = -3;
pub const OOA_TRUEHD_FAILED: i32 = -4;
pub const OOA_TRUEHD_FINISHED: i32 = -5;
pub const OOA_TRUEHD_PANIC: i32 = -6;

/// Evolution payload ID of object audio metadata.
const OAMD_PAYLOAD_ID: u32 = 11;
const PCM_ROW: usize = 16;

/// The object presentation as the latest major sync describes it (FBA extra channel meaning).
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct OoaTrueHdSixteenChannel {
    pub present: u8,
    pub dyn_object_only: u8,
    pub lfe_present: u8,
    pub lfe_only: u8,
    pub content_description: u8,
    pub isf: u8,
    pub dynamic_object_count: u8,
    pub channel_count: u8,
    pub channel_assignment: u16,
    pub reserved: u16,
}

#[repr(C)]
pub struct OoaTrueHdFrameInfo {
    pub frame_index: u64,
    pub byte_offset: u64,
    pub epoch: u64,
    /// Start of the access unit on the effective presentation's accepted-sample timeline.
    pub start_sample: u64,
    pub sample_rate: u32,
    /// Valid samples; a duplicate still reports its decoded length.
    pub sample_count: u32,
    pub channel_count: u32,
    pub presentation: u32,
    pub gap_before: u32,
    pub oamd_count: u32,
    pub label_count: u32,
    pub major_sync: u8,
    pub is_duplicate: u8,
    pub configuration_changed: u8,
    /// For an effective presentation of two channels, its decoder channel modifier from the
    /// latest major sync (0 stereo, 1 Lt/Rt, 2 Lbin/Rbin, 3 dual mono or reserved); 255 otherwise.
    pub two_channel_modifier: u8,
    /// `sample_count` rows of 16 values, of which the first `channel_count` are valid.
    pub pcm: *const i32,
    /// `ChannelLabel` discriminants as in truehd 0.9.0, one per channel when known.
    pub labels: *const u8,
    pub sixteen_channel: OoaTrueHdSixteenChannel,
}

#[repr(C)]
pub struct OoaTrueHdOamd {
    pub bytes: *const u8,
    pub size: usize,
    pub has_sample_offset: u8,
    pub has_duration: u8,
    /// Whether the crate's own OAMD parser read the payload; the fields below are zero otherwise.
    pub crate_parsed: u8,
    pub reserved: u8,
    pub sample_offset: u32,
    pub duration: u32,
    pub object_count: u32,
    pub bed_objects: u32,
    pub isf_objects: u32,
    pub dynamic_objects: u32,
    pub block_count: u32,
    pub md_sample_offset: u32,
    /// Per object and block (`object * block_count + block`): the crate's coarse
    /// position [x, y, z] (x, y in 0..1, z in -1..1), its gain in dB (-128 for minus
    /// infinity), whether the object is inactive and whether it is a bed or ISF object.
    pub positions: *const f64,
    pub gains: *const i8,
    pub inactive: *const u8,
    pub bed_or_isf: *const u8,
    /// Per block: block offset factor (32-sample units) and ramp duration in samples.
    pub block_offset_factors: *const u32,
    pub ramp_durations: *const u32,
}

struct Payload {
    bytes: Vec<u8>,
    sample_offset: Option<u32>,
    duration: Option<u32>,
    parsed: Option<ParsedPayload>,
}

struct ParsedPayload {
    object_count: u32,
    bed_objects: u32,
    isf_objects: u32,
    dynamic_objects: u32,
    block_count: u32,
    md_sample_offset: u32,
    positions: Vec<f64>,
    gains: Vec<i8>,
    inactive: Vec<u8>,
    bed_or_isf: Vec<u8>,
    block_offset_factors: Vec<u32>,
    ramp_durations: Vec<u32>,
}

impl ParsedPayload {
    fn from(payload: &ObjectAudioMetadataPayload) -> Option<Self> {
        let program = &payload.program_assignment;
        let mut parsed = ParsedPayload {
            object_count: payload.object_count as u32,
            bed_objects: program.num_bed_objects as u32,
            isf_objects: program.num_isf_objects as u32,
            dynamic_objects: program.num_dynamic_objects as u32,
            block_count: 0,
            md_sample_offset: 0,
            positions: Vec::new(),
            gains: Vec::new(),
            inactive: Vec::new(),
            bed_or_isf: Vec::new(),
            block_offset_factors: Vec::new(),
            ramp_durations: Vec::new(),
        };
        let Some(element) = &payload.object_element else {
            return Some(parsed);
        };
        let info = &element.md_update_info;
        parsed.block_count = info.num_obj_info_blocks as u32;
        parsed.md_sample_offset = info.sample_offset as u32;
        for block in &info.block_update_info {
            parsed
                .block_offset_factors
                .push(block.block_offset_factor_bits as u32);
            parsed.ramp_durations.push(block.ramp_duration as u32);
        }
        if element.object_data.len() != payload.object_count {
            return None;
        }
        for object in &element.object_data {
            if object.len() != info.num_obj_info_blocks {
                return None;
            }
            for block in object {
                parsed
                    .positions
                    .extend_from_slice(&block.object_render_info.pos3d);
                parsed.gains.push(block.object_basic_info.object_gain);
                parsed.inactive.push(block.b_object_not_active as u8);
                parsed.bed_or_isf.push(block.b_object_in_bed_or_isf as u8);
            }
        }
        Some(parsed)
    }
}

struct Frame {
    frame_index: u64,
    byte_offset: u64,
    epoch: u64,
    start_sample: u64,
    presentation: u32,
    major_sync: bool,
    configuration_changed: bool,
    decoded: DecodedAccessUnit,
    labels: Vec<u8>,
    payloads: Vec<Payload>,
    sixteen_channel: OoaTrueHdSixteenChannel,
    modifiers: [u8; 3],
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Lifecycle {
    Active,
    Failed,
    Finished,
}

pub struct OoaTrueHd {
    presentation: usize,
    strict: bool,
    extractor: Extractor,
    parser: Parser,
    decoder: Decoder,
    lifecycle: Lifecycle,
    bytes_received: u64,
    next_sample: u64,
    epoch: u64,
    output: Option<(u32, usize, Vec<ChannelLabel>)>,
    sixteen_channel: OoaTrueHdSixteenChannel,
    modifiers: [u8; 3],
    queue: VecDeque<Frame>,
    current: Option<Frame>,
    error: Option<String>,
}

impl OoaTrueHd {
    fn new(presentation: usize, strict: bool) -> Self {
        let mut parser = Parser::default();
        parser.set_required_presentations(&Self::required_for(presentation));
        parser.set_check_fifo(false);
        let mut decoder = Decoder::default();
        // Strict decoding fails on parser and decoder warnings, which makes every
        // restart header's lossless_check comparison and every stream consistency
        // check fatal, as in the crate's own lossless tests.
        if strict {
            parser.set_fail_level(log::Level::Warn);
            decoder.set_fail_level(log::Level::Warn);
        }
        Self {
            presentation,
            strict,
            extractor: Extractor::default(),
            parser,
            decoder,
            lifecycle: Lifecycle::Active,
            bytes_received: 0,
            next_sample: 0,
            epoch: 0,
            output: None,
            sixteen_channel: OoaTrueHdSixteenChannel::default(),
            modifiers: [u8::MAX; 3],
            queue: VecDeque::new(),
            current: None,
            error: None,
        }
    }

    fn required_for(presentation: usize) -> [bool; MAX_PRESENTATIONS] {
        let mut required = [false; MAX_PRESENTATIONS];
        required[presentation] = true;
        required
    }

    fn fail(&mut self, code: i32, message: String) -> i32 {
        self.lifecycle = Lifecycle::Failed;
        self.error = Some(message);
        code
    }

    fn drain(&mut self) -> i32 {
        let required = Self::required_for(self.presentation);
        loop {
            let frame = match self.extractor.next() {
                Some(Ok(frame)) => frame,
                Some(Err(ExtractError::InsufficientData)) | None => return OOA_TRUEHD_OK,
                Some(Err(error)) => {
                    return self.fail(OOA_TRUEHD_CORRUPT, format!("extract: {error}"));
                }
            };
            let access_unit = match self.parser.parse(&frame) {
                Ok(access_unit) => access_unit,
                Err(error) => {
                    return self.fail(
                        OOA_TRUEHD_CORRUPT,
                        format!(
                            "parse access unit {} at byte {}: {error:#}",
                            frame.index, frame.offset
                        ),
                    );
                }
            };
            // Branch points would otherwise accumulate in the parser.
            let _ = self.parser.take_branches();
            if let Some(major) = &access_unit.major_sync_info {
                let format = &major.format_info;
                self.modifiers = [
                    format.twoch_decoder_channel_modifier,
                    format.sixch_decoder_channel_modifier,
                    format.eightch_decoder_channel_modifier,
                ];
                self.sixteen_channel = match major.channel_meaning.extra_channel_meaning() {
                    Some(extra) => OoaTrueHdSixteenChannel {
                        present: 1,
                        dyn_object_only: extra.dyn_object_only as u8,
                        lfe_present: extra.lfe_present as u8,
                        lfe_only: extra.lfe_only as u8,
                        content_description: extra.sixteench_content_description,
                        isf: extra.sixteench_isf,
                        dynamic_object_count: extra.sixteench_dynamic_object_count,
                        channel_count: extra.sixteench_channel_count,
                        channel_assignment: extra.sixteench_channel_assignment,
                        reserved: 0,
                    },
                    None => OoaTrueHdSixteenChannel::default(),
                };
            }
            let decoded = match self.decoder.decode_presentations(&access_unit, &required) {
                Ok(decoded) => decoded,
                Err(error) => {
                    return self.fail(
                        OOA_TRUEHD_CORRUPT,
                        format!(
                            "decode access unit {} at byte {}: {error:#}",
                            frame.index, frame.offset
                        ),
                    );
                }
            };
            // The requested presentation resolves to one effective presentation.
            let Some((presentation, decoded)) = decoded
                .into_iter()
                .enumerate()
                .find_map(|(index, decoded)| decoded.map(|decoded| (index, decoded)))
            else {
                return self.fail(
                    OOA_TRUEHD_CORRUPT,
                    format!(
                        "access unit {} produced no decoded presentation",
                        frame.index
                    ),
                );
            };

            let output = (
                decoded.sampling_frequency,
                decoded.channel_count,
                decoded.channel_labels.clone(),
            );
            let output_changed = self
                .output
                .as_ref()
                .is_some_and(|current| *current != output);
            if output_changed || self.output.is_none() {
                self.output = Some(output);
            }
            let configuration_changed = output_changed || decoded.substream_info_changed;
            if configuration_changed {
                self.epoch += 1;
            }

            let mut payloads = Vec::new();
            if presentation == 3
                && let Some(extra) = &access_unit.extra_data
                && let Some(evo) = &extra.evo_frame
            {
                for payload in &evo.evo_payloads {
                    if payload.evo_payload_id != OAMD_PAYLOAD_ID {
                        continue;
                    }
                    let parsed = ObjectAudioMetadataPayload::read(&payload.evo_payload_byte)
                        .ok()
                        .and_then(|parsed| ParsedPayload::from(&parsed));
                    payloads.push(Payload {
                        bytes: payload.evo_payload_byte.clone(),
                        sample_offset: payload.evo_payload_config.smploffst,
                        duration: payload.evo_payload_config.duration,
                        parsed,
                    });
                }
            }

            let start_sample = self.next_sample;
            if !decoded.is_duplicate {
                self.next_sample += decoded.sample_length as u64;
            }
            let labels = decoded
                .channel_labels
                .iter()
                .map(|label| *label as u8)
                .collect();
            self.queue.push_back(Frame {
                frame_index: frame.index,
                byte_offset: frame.offset,
                epoch: self.epoch,
                start_sample,
                presentation: presentation as u32,
                major_sync: access_unit.major_sync_info.is_some(),
                configuration_changed,
                decoded,
                labels,
                payloads,
                sixteen_channel: self.sixteen_channel,
                modifiers: self.modifiers,
            });
        }
    }
}

const PANIC_MESSAGE: &str = "the truehd crate panicked";

/// Creates a decoder for presentation 0 to 3. `strict` makes parser and decoder warnings,
/// including a failed lossless_check, fatal. Returns null for an invalid presentation.
#[unsafe(no_mangle)]
pub extern "C" fn ooa_truehd_create(presentation: u32, strict: u8) -> *mut OoaTrueHd {
    if presentation as usize >= MAX_PRESENTATIONS {
        return std::ptr::null_mut();
    }
    catch_unwind(|| Box::into_raw(Box::new(OoaTrueHd::new(presentation as usize, strict != 0))))
        .unwrap_or(std::ptr::null_mut())
}

/// # Safety
/// `decoder` is null or was returned by `ooa_truehd_create` and not yet destroyed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_destroy(decoder: *mut OoaTrueHd) {
    if decoder.is_null() {
        return;
    }
    let decoder = unsafe { Box::from_raw(decoder) };
    let _ = catch_unwind(AssertUnwindSafe(move || drop(decoder)));
}

/// Accepts a fragment and decodes every access unit it completes into the queue.
///
/// # Safety
/// `decoder` is valid; `data` points to `size` readable bytes, or `size` is zero.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_push(
    decoder: *mut OoaTrueHd,
    data: *const u8,
    size: usize,
) -> i32 {
    let Some(decoder) = (unsafe { decoder.as_mut() }) else {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    };
    if size != 0 && data.is_null() {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    }
    match decoder.lifecycle {
        Lifecycle::Failed => return OOA_TRUEHD_FAILED,
        Lifecycle::Finished => return OOA_TRUEHD_FINISHED,
        Lifecycle::Active => {}
    }
    if size == 0 {
        return OOA_TRUEHD_OK;
    }
    let bytes = unsafe { std::slice::from_raw_parts(data, size) };
    let result = catch_unwind(AssertUnwindSafe(|| {
        decoder.bytes_received += bytes.len() as u64;
        decoder.extractor.push_bytes(bytes);
        decoder.drain()
    }));
    match result {
        Ok(code) => code,
        Err(_) => decoder.fail(OOA_TRUEHD_PANIC, PANIC_MESSAGE.into()),
    }
}

/// Declares the end of input. A buffered partial access unit is truncation.
///
/// # Safety
/// `decoder` is valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_finish(decoder: *mut OoaTrueHd) -> i32 {
    let Some(decoder) = (unsafe { decoder.as_mut() }) else {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    };
    match decoder.lifecycle {
        Lifecycle::Failed => return OOA_TRUEHD_FAILED,
        Lifecycle::Finished => return OOA_TRUEHD_OK,
        Lifecycle::Active => {}
    }
    let Ok(consumed) = catch_unwind(AssertUnwindSafe(|| decoder.extractor.stream_position()))
    else {
        return decoder.fail(OOA_TRUEHD_PANIC, PANIC_MESSAGE.into());
    };
    if consumed != decoder.bytes_received {
        let received = decoder.bytes_received;
        return decoder.fail(
            OOA_TRUEHD_TRUNCATED,
            format!("incomplete input: consumed {consumed} of {received} bytes"),
        );
    }
    decoder.lifecycle = Lifecycle::Finished;
    OOA_TRUEHD_OK
}

/// Drops all stream, queue and failure state; keeps presentation and strictness.
///
/// # Safety
/// `decoder` is valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_reset(decoder: *mut OoaTrueHd) {
    if let Some(decoder) = unsafe { decoder.as_mut() } {
        let (presentation, strict) = (decoder.presentation, decoder.strict);
        let _ = catch_unwind(AssertUnwindSafe(|| {
            *decoder = OoaTrueHd::new(presentation, strict)
        }));
    }
}

/// Pops the next decoded access unit and describes it. Pointers stay valid until the
/// next call on this decoder other than `ooa_truehd_oamd` and `ooa_truehd_error`.
///
/// # Safety
/// `decoder` and `info` are valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_next(
    decoder: *mut OoaTrueHd,
    info: *mut OoaTrueHdFrameInfo,
) -> i32 {
    let (Some(decoder), Some(info)) = (unsafe { decoder.as_mut() }, unsafe { info.as_mut() })
    else {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    };
    decoder.current = decoder.queue.pop_front();
    let Some(frame) = &decoder.current else {
        return OOA_TRUEHD_NEED_INPUT;
    };
    let decoded = &frame.decoded;
    let rows = decoded.sample_length.min(decoded.pcm_data.len());
    *info = OoaTrueHdFrameInfo {
        frame_index: frame.frame_index,
        byte_offset: frame.byte_offset,
        epoch: frame.epoch,
        start_sample: frame.start_sample,
        sample_rate: decoded.sampling_frequency,
        sample_count: rows as u32,
        channel_count: decoded.channel_count.min(PCM_ROW) as u32,
        presentation: frame.presentation,
        gap_before: decoded.gap_before as u32,
        oamd_count: frame.payloads.len() as u32,
        label_count: frame.labels.len() as u32,
        major_sync: frame.major_sync as u8,
        is_duplicate: decoded.is_duplicate as u8,
        configuration_changed: frame.configuration_changed as u8,
        two_channel_modifier: match frame.presentation {
            0..=2 if decoded.channel_count == 2 => frame.modifiers[frame.presentation as usize],
            _ => u8::MAX,
        },
        pcm: decoded.pcm_data.as_ptr() as *const i32,
        labels: frame.labels.as_ptr(),
        sixteen_channel: frame.sixteen_channel,
    };
    OOA_TRUEHD_OK
}

/// Describes OAMD payload `index` of the current access unit.
///
/// # Safety
/// `decoder` and `out` are valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_oamd(
    decoder: *const OoaTrueHd,
    index: u32,
    out: *mut OoaTrueHdOamd,
) -> i32 {
    let (Some(decoder), Some(out)) = (unsafe { decoder.as_ref() }, unsafe { out.as_mut() }) else {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    };
    let Some(payload) = decoder
        .current
        .as_ref()
        .and_then(|frame| frame.payloads.get(index as usize))
    else {
        return OOA_TRUEHD_INVALID_ARGUMENT;
    };
    let parsed = payload.parsed.as_ref();
    *out = OoaTrueHdOamd {
        bytes: payload.bytes.as_ptr(),
        size: payload.bytes.len(),
        has_sample_offset: payload.sample_offset.is_some() as u8,
        has_duration: payload.duration.is_some() as u8,
        crate_parsed: parsed.is_some() as u8,
        reserved: 0,
        sample_offset: payload.sample_offset.unwrap_or(0),
        duration: payload.duration.unwrap_or(0),
        object_count: parsed.map_or(0, |p| p.object_count),
        bed_objects: parsed.map_or(0, |p| p.bed_objects),
        isf_objects: parsed.map_or(0, |p| p.isf_objects),
        dynamic_objects: parsed.map_or(0, |p| p.dynamic_objects),
        block_count: parsed.map_or(0, |p| p.block_count),
        md_sample_offset: parsed.map_or(0, |p| p.md_sample_offset),
        positions: parsed.map_or(std::ptr::null(), |p| p.positions.as_ptr()),
        gains: parsed.map_or(std::ptr::null(), |p| p.gains.as_ptr()),
        inactive: parsed.map_or(std::ptr::null(), |p| p.inactive.as_ptr()),
        bed_or_isf: parsed.map_or(std::ptr::null(), |p| p.bed_or_isf.as_ptr()),
        block_offset_factors: parsed.map_or(std::ptr::null(), |p| p.block_offset_factors.as_ptr()),
        ramp_durations: parsed.map_or(std::ptr::null(), |p| p.ramp_durations.as_ptr()),
    };
    OOA_TRUEHD_OK
}

/// Copies the last error message, NUL-terminated and cut to `capacity`, and returns its
/// full length in bytes. Zero when there is none.
///
/// # Safety
/// `decoder` is valid; `buffer` holds `capacity` bytes or `capacity` is zero.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ooa_truehd_error(
    decoder: *const OoaTrueHd,
    buffer: *mut std::ffi::c_char,
    capacity: usize,
) -> usize {
    let Some(decoder) = (unsafe { decoder.as_ref() }) else {
        return 0;
    };
    let Some(message) = &decoder.error else {
        return 0;
    };
    if capacity > 0 && !buffer.is_null() {
        let count = message.len().min(capacity - 1);
        unsafe {
            std::ptr::copy_nonoverlapping(message.as_ptr(), buffer.cast::<u8>(), count);
            *buffer.add(count) = 0;
        }
    }
    message.len()
}
