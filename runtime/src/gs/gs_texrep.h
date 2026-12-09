// HD texture packs: dumps of the textures the game samples and replacement images for them,
// both keyed by content (texel data + the palette entries it uses). See gs_texrep.cpp.
#pragma once
#include "../common.h"

namespace gs {
namespace texrep {

// a replacement image in GS 32-bit texel format (R | G << 8 | B << 16 | A << 24, alpha 0..128)
struct Image {
    int w = 0, h = 0;
    std::vector<u32> px;
    u32 dxgi = 0;           // != 0: block-compressed (DDS from a PCSX2 pack): top level in blocks, px empty
    std::vector<u8> blocks;
};

// folders "textures" (replacements: <16 hex digit key>[anything].png, subfolders allowed) and "texdump"
void init(bool dump);
bool have_pack();         // at least one replacement image exists
bool translated(u64 key); // replaced from lang\de_tex: applies even with the HD textures off
bool dumping();

enum State { NONE, LOADING, READY };
// READY: *img stays valid until release() is called for the key
State lookup(u64 key, const Image** img);
void release(u64 key);    // the caller copied the image: free the memory (a later lookup loads again)

bool dumped(u64 key);     // already dumped (this session or an earlier one) or replaced
// writes texdump/<key>.png in the background (raw: texel data + palette, written as <key>.bin
// when not empty); info goes to texdump/index.txt
void dump(u64 key, int w, int h, std::vector<u32>&& px, const std::string& info, std::vector<u8>&& raw);

u64 hash(const void* data, size_t bytes, u64 seed);

// PCSX2 texture packs (textures\<serial>\replacements\<TEX0 hash>[-<CLUT hash>]-<bits>.png anywhere under
// textures\): their names become keys of the same table
bool has(u64 key);
bool have_pcsx2();
u64 pcsx2_key(u64 tex0_hash, u64 clut_hash, u32 bits);
}  // namespace texrep
}  // namespace gs
