# webmdmx
This filter demultiplexes WebM and Matroska files using nestegg: the first video track, in AV1, VP8, VP9, H.264, HEVC or FFV1, and every audio track in Vorbis, Opus, AAC, FLAC, MP3, AC-3, E-AC-3, Dolby TrueHD, MLP or, beside a picture, PCM, for the filters that decode them.

## What is read

- The first video track and every audio track in one of these codecs. Each goes to its own
  filter: `libaom_1` (AV1), `libvpx_1` (VP8, VP9), `h264bsd_1` or `ffmpeg-h264_1` (H.264),
  `libde265_1` (HEVC), `ffmpeg-ffv1_1` (FFV1), `vorbis_1`, `libopus_1`, `libfaad_1` (AAC), `libflac_1`, `libmad_1`
  (MP3), `liba52_1` (AC-3), `ffmpeg-eac3_1` (E-AC-3), `ffmpeg-truehd_1` (TrueHD, MLP). Raw sound needs none, but is
  only read beside a picture.
- FFV1 named the older way, `V_MS/VFW/FOURCC`, too.
- Tracks whose packets had a common start taken off (header stripping). Those that are
  compressed with zlib, or encrypted, are left out.
- Subtitles, chapters and attachments are left out.


## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute isobmff_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
