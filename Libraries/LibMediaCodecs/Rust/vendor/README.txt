Third-party crates that the build takes from this directory rather than from crates.io.

tenlux-mediacodec 0.5.0-alpha.3 (BSD-2-Clause, https://github.com/TenLux-dev/tenlux-mediacodec)
    The core of the MediaCodec video decoder of Android (src/mediacodec). It is the .crate file that crates.io
    publishes, unpacked and unchanged:
        sha256 of tenlux-mediacodec-0.5.0-alpha.3.crate:
        49e65a547dcbec632f6e5b486ccb372d38e56ff8aef352af387a8aef82cb599d
    To check it, or to take a new version, download the .crate from
    https://static.crates.io/crates/tenlux-mediacodec/tenlux-mediacodec-<version>.crate, compare its sha256 with the
    "checksum" of the crates.io index, unpack it here and read the change: the crate has no build script, and only
    src/ffi/android.rs has unsafe code.
