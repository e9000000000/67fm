# libwebp decoder

These are the decoder sources from the [libwebp 1.6.0 release](https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.6.0.tar.gz).
The archive's SHA-256 is
`e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564`.

The subset includes the C sources listed under libwebpdecode_la_SOURCES in
src/dec/Makefile.am, COMMON_SOURCES in src/dsp and src/utils, the SSE2 decoder
sources in src/dsp, and their headers. The only local source addition is
src/webp/config.h for x64 MSVC. The build links the decoder statically.
See COPYING, PATENTS and AUTHORS for the upstream notices.
