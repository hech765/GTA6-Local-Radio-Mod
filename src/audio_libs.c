// Single compilation unit for third-party decoder/image headers.
// Include stb_image first so stb_vorbis internal macros (L, R, C) cannot collide.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_GIF
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "../third_party/stb_image.h"

// Strip all unused miniaudio subsystems (playback devices, engine, node graph, encoding)
// to minimize binary size and memory footprint.
#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"

#define MA_NO_DEVICE_IO
#define MA_NO_THREADING
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MINIAUDIO_IMPLEMENTATION
#include "../third_party/miniaudio.h"

#undef STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"
