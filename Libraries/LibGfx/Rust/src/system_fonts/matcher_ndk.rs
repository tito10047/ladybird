/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Matches installed fonts by the rules of Android, through the font matcher of the NDK (API level 29).

use super::code_point_text::CodePointText;
use super::matcher::{SystemFontMatch, load, loadable_file};
use super::to_utf8;
use crate::face::FfiFaceStyle;
use crate::font::{FfiFontRequest, FontHandle};
use ak::Utf16FlyString;
use std::cell::UnsafeCell;
use std::collections::HashSet;
use std::ffi::{CStr, CString, c_char};
use std::ptr::NonNull;
use std::sync::LazyLock;

/// `AFontMatcher`
#[repr(C)]
struct AFontMatcher(UnsafeCell<[u8; 0]>);

/// `AFont`
#[repr(C)]
struct AFont(UnsafeCell<[u8; 0]>);

/// `ASystemFontIterator`
#[repr(C)]
struct ASystemFontIterator(UnsafeCell<[u8; 0]>);

// NB: cbindgen would copy these declarations into RustFFI.h.
/// cbindgen:ignore
mod ffi {
    use super::*;

    unsafe extern "C" {
        pub fn AFontMatcher_create() -> *mut AFontMatcher;
        pub fn AFontMatcher_destroy(matcher: *mut AFontMatcher);
        pub fn AFontMatcher_setStyle(matcher: *mut AFontMatcher, weight: u16, italic: bool);
        pub fn AFontMatcher_setLocales(matcher: *mut AFontMatcher, language_tags: *const c_char);
        pub fn AFontMatcher_match(
            matcher: *const AFontMatcher,
            family_name: *const c_char,
            text: *const u16,
            text_length: u32,
            run_length: *mut u32,
        ) -> *mut AFont;

        pub fn AFont_close(font: *mut AFont);
        pub fn AFont_getFontFilePath(font: *const AFont) -> *const c_char;
        pub fn AFont_getCollectionIndex(font: *const AFont) -> usize;

        pub fn ASystemFontIterator_open() -> *mut ASystemFontIterator;
        pub fn ASystemFontIterator_close(iterator: *mut ASystemFontIterator);
        pub fn ASystemFontIterator_next(iterator: *mut ASystemFontIterator) -> *mut AFont;

        /// From bionic's <sys/system_properties.h>. The value has room for `PROP_VALUE_MAX` bytes.
        pub fn __system_property_get(name: *const c_char, value: *mut c_char) -> i32;
    }
}

/// `PROP_VALUE_MAX`
const PROP_VALUE_MAX: usize = 92;

/// A family name that no font has. The matcher answers for it with the default family, which it also gives for every
/// other family that it does not know.
const UNKNOWN_FAMILY: &CStr = c"ladybird-unknown-family";

/// The family that the matcher answers with for an unknown family, which is the default for text.
const DEFAULT_FAMILY: &str = "sans-serif";

/// https://www.unicode.org/reports/tr51/#Emoji_Script
/// The script subtag Zsye asks for emoji presentation, which the matcher gives with the color emoji font.
const EMOJI_LOCALE: &CStr = c"und-Zsye";

/// A font that the matcher gives.
struct Font(NonNull<AFont>);

impl Font {
    /// Takes over a font that the caller would close, if there is one.
    fn adopt(font: *mut AFont) -> Option<Self> {
        NonNull::new(font).map(Self)
    }

    /// The face of the font file, if a typeface loads from it.
    fn file_match(&self) -> Option<SystemFontMatch> {
        // SAFETY: The font is live, and the path lives as long as the font.
        let (path, ttc_index) = unsafe {
            let path = CStr::from_ptr(ffi::AFont_getFontFilePath(self.0.as_ptr()));
            (path.to_bytes().to_vec(), ffi::AFont_getCollectionIndex(self.0.as_ptr()))
        };
        loadable_file(&path, u32::try_from(ttc_index).ok()?).map(SystemFontMatch::File)
    }
}

impl Drop for Font {
    fn drop(&mut self) {
        // SAFETY: The font is closed once, here.
        unsafe { ffi::AFont_close(self.0.as_ptr()) };
    }
}

/// A matcher for one style and list of locales. Matchers are not shared between threads.
struct Matcher(NonNull<AFontMatcher>);

impl Matcher {
    fn new(style: FfiFaceStyle, locales: &CStr) -> Option<Self> {
        // SAFETY: The matcher is new, and the matcher copies the locales.
        unsafe {
            let matcher = Self(NonNull::new(ffi::AFontMatcher_create())?);
            ffi::AFontMatcher_setStyle(matcher.0.as_ptr(), style.weight.clamp(1, 1000), style.slope != 0);
            ffi::AFontMatcher_setLocales(matcher.0.as_ptr(), locales.as_ptr());
            Some(matcher)
        }
    }

    /// The font for the first code point of text, which is never empty, in a family. The matcher answers with a font
    /// even when no font has the code point, and with the default family when it does not know the family.
    fn match_text(&self, family: &CStr, text: &[u16]) -> Option<Font> {
        debug_assert!(!text.is_empty());
        // SAFETY: The name ends with a null character, the text is not empty, and the caller gets the font.
        Font::adopt(unsafe {
            ffi::AFontMatcher_match(
                self.0.as_ptr(),
                family.as_ptr(),
                text.as_ptr(),
                text.len() as u32,
                std::ptr::null_mut(),
            )
        })
    }
}

impl Drop for Matcher {
    fn drop(&mut self) {
        // SAFETY: The matcher is destroyed once, here.
        unsafe { ffi::AFontMatcher_destroy(self.0.as_ptr()) };
    }
}

fn system_property(name: &CStr) -> Option<String> {
    let mut value = [0 as c_char; PROP_VALUE_MAX];
    // SAFETY: The name ends with a null character, and the value has room for any property.
    let length = unsafe { ffi::__system_property_get(name.as_ptr(), value.as_mut_ptr()) };
    if length <= 0 {
        return None;
    }
    // SAFETY: The function ends the value with a null character.
    let value = unsafe { CStr::from_ptr(value.as_ptr()) };
    value.to_str().ok().map(str::to_string)
}

/// The locale of the user, which picks among the fonts of a script, such as the forms of Han characters.
fn user_locales() -> &'static CStr {
    static USER_LOCALES: LazyLock<CString> = LazyLock::new(|| {
        let locale = system_property(c"persist.sys.locale")
            .or_else(|| system_property(c"ro.product.locale"))
            .unwrap_or_default();
        CString::new(locale).unwrap_or_default()
    });
    &USER_LOCALES
}

/// The name of a family that the matcher takes, unless the name cannot be passed to it.
fn family_name(family: &Utf16FlyString) -> Option<CString> {
    CString::new(to_utf8(family)).ok()
}

/// The match for a family, unless the matcher does not know the family and answers with the default one.
fn match_known_family(family: &Utf16FlyString, style: FfiFaceStyle) -> Option<SystemFontMatch> {
    // Each family has Latin letters, apart from symbol fonts, which the matcher gives for them anyway.
    let text = [u16::from(b'a')];
    let matcher = Matcher::new(style, user_locales())?;
    let font = matcher.match_text(&family_name(family)?, &text)?.file_match()?;
    // NB: The aliases of the default family, such as 'Arial' on most devices, cannot be told from an unknown family.
    //     They are matched to the default family through the generic family 'sans-serif' all the same.
    let is_default_family = to_utf8(family).eq_ignore_ascii_case(DEFAULT_FAMILY);
    if !is_default_family && matcher.match_text(UNKNOWN_FAMILY, &text)?.file_match().as_ref() == Some(&font) {
        return None;
    }
    Some(font)
}

pub(super) fn match_family_style(family: &Utf16FlyString, style: FfiFaceStyle) -> Option<SystemFontMatch> {
    match_known_family(family, style)
}

/// NB: The fonts of Android have fallback lists per family for a few families only, such as 'serif', so the base family
///     is usually empty.
pub(super) fn match_code_point(
    code_point: u32,
    base_family: &Utf16FlyString,
    style: FfiFaceStyle,
    prefer_color_emoji: bool,
) -> Option<SystemFontMatch> {
    if code_point > 0x10FFFF || (0xD800..=0xDFFF).contains(&code_point) {
        return None;
    }
    let locales = if prefer_color_emoji {
        EMOJI_LOCALE
    } else {
        user_locales()
    };
    let family = if base_family.is_empty() || prefer_color_emoji {
        CString::new(DEFAULT_FAMILY).ok()?
    } else {
        family_name(base_family)?
    };
    let text = CodePointText::new(code_point);
    let font = Matcher::new(style, locales)?
        .match_text(&family, text.code_units())?
        .file_match()?;

    // The matcher gives a font for drawing tofu when no font has the code point.
    let typeface = load(font.clone())?;
    FontHandle::new(typeface.font(&FfiFontRequest::at_size(12.0)))
        .contains_glyph(code_point)
        .then_some(font)
}

pub(super) fn resolve_family(family: &Utf16FlyString, weight: u16, slope: u8) -> Option<Utf16FlyString> {
    let style = FfiFaceStyle {
        weight,
        width: 5,
        slope,
    };
    let typeface = load(match_known_family(family, style)?)?;
    let resolved = typeface.facts().family.clone();
    (!resolved.is_empty()).then_some(resolved)
}

/// The installed font files, including the ones that the system updates outside of /system/fonts, such as emoji.
pub(super) fn installed_font_paths() -> Vec<Vec<u8>> {
    // SAFETY: The iterator is closed below, and each font that it gives is closed by `Font`.
    let Some(iterator) = NonNull::new(unsafe { ffi::ASystemFontIterator_open() }) else {
        return vec![b"/system/fonts".to_vec()];
    };
    let mut seen = HashSet::new();
    let mut paths = Vec::new();
    // SAFETY: See above.
    while let Some(font) = Font::adopt(unsafe { ffi::ASystemFontIterator_next(iterator.as_ptr()) }) {
        // SAFETY: The font is live, and the path lives as long as the font.
        let path = unsafe { CStr::from_ptr(ffi::AFont_getFontFilePath(font.0.as_ptr())) }
            .to_bytes()
            .to_vec();
        if seen.insert(path.clone()) {
            paths.push(path);
        }
    }
    // SAFETY: See above.
    unsafe { ffi::ASystemFontIterator_close(iterator.as_ptr()) };
    paths
}
