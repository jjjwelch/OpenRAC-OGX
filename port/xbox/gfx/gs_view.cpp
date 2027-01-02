// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The GS translation of gs_view.h. Facts about the chip (GIF tags, VIF codes, DMA tags, register
// fields, the memory layout) are from its public documentation, as renderer/direct/gs.h records
// them.

#include <xmmintrin.h>
#include "xbox/gfx/gs_view.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include "common/log.h"
#include "renderer/direct/gs.h"
#include "renderer/textures/texture.h"
#include "openrac/xbox_wide.h"
#if defined(OPENRAC_XBOX)
#include "openrac/guest.h"
#include "openrac/xbox_sheets.h"
#endif
#include "xbox/gfx/icons.h"

namespace openrac::gsview {
namespace gs = openrac::renderer::gs;
using u64 = std::uint64_t;

namespace {

constexpr std::uint32_t kMemBytes = 4u << 20;  // the chip's local memory
// Writes are tracked by block (256 bytes): a texture is read again only when a block it spans
// changed (by 8 KB page, a small upload next to the HUD's fonts had every texture on its page read
// again each frame).
constexpr std::uint32_t kGenBytes = 256;
constexpr std::uint32_t kPages = kMemBytes / kGenBytes;

// The layout a format is stored in: the "H" formats are indices inside 32-bit pixels.
std::uint8_t layout_of(std::uint8_t psm) {
    switch (psm) {
        case gs::kPsmt8h:
        case gs::kPsmt4hl:
        case gs::kPsmt4hh:
            return gs::kPsmct32;
        case gs::kPsmz32:
            return gs::kPsmct32;
        case gs::kPsmz24:
            return gs::kPsmct24;
        case gs::kPsmz16:
            return gs::kPsmct16;
        case gs::kPsmz16s:
            return gs::kPsmct16s;
        default:
            return psm;
    }
}

// Bits a pixel of `psm` holds as it is written and read (an "H" format's index alone).
int pixel_bits(std::uint8_t psm) {
    switch (psm) {
        case gs::kPsmct32:
        case gs::kPsmz32:
            return 32;
        case gs::kPsmct24:
        case gs::kPsmz24:
            return 24;
        case gs::kPsmct16:
        case gs::kPsmct16s:
        case gs::kPsmz16:
        case gs::kPsmz16s:
            return 16;
        case gs::kPsmt8:
        case gs::kPsmt8h:
            return 8;
        case gs::kPsmt4:
        case gs::kPsmt4hl:
        case gs::kPsmt4hh:
            return 4;
        default:
            return 0;
    }
}

// The nibble within a 32-bit pixel where an "H" format's index starts.
std::uint32_t high_nibble(std::uint8_t psm) {
    switch (psm) {
        case gs::kPsmt8h:
        case gs::kPsmt4hl:
            return 6;
        case gs::kPsmt4hh:
            return 7;
        default:
            return 0;
    }
}

}  // namespace

// ---- The chip's memory ----

// A 64-bit hash of `n` bytes (two 32-bit lanes: the Pentium III multiplies 32 bits at a time).
// What finds an upload or a texture's pages the same as before without comparing them byte by
// byte against a kept copy, which read twice the memory (the pause menu: 3 MB a frame).
inline std::uint64_t hash_bytes(const std::uint8_t* p, std::size_t n, std::uint64_t seed = 0) {
    std::uint32_t a = 2166136261u ^ static_cast<std::uint32_t>(seed), b = 0x9E3779B9u ^ static_cast<std::uint32_t>(seed >> 32);
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        std::uint32_t w;
        std::memcpy(&w, p + i, 4);
        a = (a ^ w) * 16777619u;
        b = (b + w) * 2654435761u;
        b = (b << 13) | (b >> 19);
    }
    for (; i < n; ++i) {
        a = (a ^ p[i]) * 16777619u;
        b = (b + p[i]) * 2654435761u;
    }
    a ^= static_cast<std::uint32_t>(n);
    return (std::uint64_t{a} << 32) | (b ^ (a >> 7));
}

struct Memory {
    std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(kMemBytes);
    std::vector<std::uint32_t> page_gen = std::vector<std::uint32_t>(kPages, 1);
    std::uint32_t gen = 1;

    // The nibble of pixel (x, y) of a `psm` buffer at block `bp`, `bw` wide.
    static std::uint32_t nibble(std::uint8_t psm, int x, int y, std::uint32_t bp, std::uint32_t bw) {
        const u64 n = renderer::swizzle::nibble_address(layout_of(psm), x, y, bp, bw) + high_nibble(psm);
        return static_cast<std::uint32_t>(n % (u64{kMemBytes} * 2));
    }

    // nibble() a page at a time: within a page a pixel's place depends only on where in the page
    // it is, so one table per layout gives it, and the page's first block the rest.
    struct PageTable {
        int pw = 0, ph = 0;
        int pw_shift = 0, ph_shift = 0;  // log2 of pw and ph (powers of two: no division a pixel)
        std::vector<std::uint32_t> off;  // nibbles from the page's start, row by row
    };
    static const PageTable& page_table(std::uint8_t layout) {
        static PageTable tables[64];  // by layout (a PSM value)
        const int bits = pixel_bits(layout);
        const int which = bits == 32 || bits == 24 ? 0 : bits == 16 ? 1 : bits == 8 ? 2 : 3;
        PageTable& t = tables[layout & 63];
        if (t.off.empty()) {
            static const int dims[4][2] = {{64, 32}, {64, 64}, {128, 64}, {128, 128}};
            t.pw = dims[which][0];
            t.ph = dims[which][1];
            t.pw_shift = t.pw == 128 ? 7 : 6;
            t.ph_shift = t.ph == 128 ? 7 : t.ph == 64 ? 6 : 5;
            t.off.resize(static_cast<std::size_t>(t.pw) * t.ph);
            for (int y = 0; y < t.ph; ++y) {
                for (int x = 0; x < t.pw; ++x) {
                    t.off[static_cast<std::size_t>(y) * t.pw + x] =
                        static_cast<std::uint32_t>(renderer::swizzle::nibble_address(layout, x, y, 0, 2));
                }
            }
        }
        return t;
    }

    // Where the 256 pixels of an 8-bit block (16x16) are among its 256 bytes, row by row: the same in
    // every block.
    static const std::uint8_t* block8() {
        static std::uint8_t at[256];
        static bool made = false;
        if (!made) {
            const PageTable& t = page_table(gs::kPsmt8);
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    at[y * 16 + x] = static_cast<std::uint8_t>(t.off[(static_cast<std::size_t>(y) << t.pw_shift) + x] / 2);
                }
            }
            made = true;
        }
        return at;
    }

    // Where the 64 pixels of a 32-bit block (8x8) are among its 64 words.
    static const std::uint8_t* block32() {
        static std::uint8_t at[64];
        static bool made = false;
        if (!made) {
            const PageTable& t = page_table(gs::kPsmct32);
            for (int y = 0; y < 8; ++y) {
                for (int x = 0; x < 8; ++x) {
                    at[y * 8 + x] = static_cast<std::uint8_t>(t.off[(static_cast<std::size_t>(y) << t.pw_shift) + x] / 8);
                }
            }
            made = true;
        }
        return at;
    }

    // nibble(), through the page tables.
    static std::uint32_t nibble_fast(std::uint8_t psm, int x, int y, std::uint32_t bp, std::uint32_t bw) {
        const std::uint8_t layout = layout_of(psm);
        const PageTable& t = page_table(layout);
        const int bits = pixel_bits(psm);
        const std::uint32_t per_row = (bits == 8 || bits == 4) && layout == psm
                                          ? std::max<std::uint32_t>(bw / 2, 1) : bw;
        // x and y are never negative here (rectangles from (0, 0), transfers inside the buffer).
        const std::uint32_t ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
        const std::uint32_t page = (uy >> t.ph_shift) * per_row + (ux >> t.pw_shift);
        const std::uint32_t n = ((bp + page * 32) * 512
                                 + t.off[((uy & static_cast<std::uint32_t>(t.ph - 1)) << t.pw_shift) + (ux & static_cast<std::uint32_t>(t.pw - 1))]
                                 + high_nibble(psm)) % (kMemBytes * 2);
#if !defined(OPENRAC_XBOX)
        static const bool check = std::getenv("OPENRAC_GSVIEW_CHECK") != nullptr;
        if (check && n != nibble(psm, x, y, bp, bw)) {
            std::fprintf(stderr, "nibble_fast: psm %u bp %u bw %u (%d,%d)\n", psm, bp, bw, x, y);
            std::abort();
        }
#endif
        return n;
    }

    // Calls `each(x, y, value)` for every pixel of the w x h rectangle at (0, 0) of a `psm`
    // buffer at block `bp`, `bw` wide: the same values as get(psm, nibble(psm, x, y, bp, bw)).
    template <class Each>
    void read_rect(std::uint8_t psm, std::uint32_t bp, std::uint32_t bw, int w, int h, Each each) const {
        const std::uint8_t layout = layout_of(psm);
        const PageTable& t = page_table(layout);
        const int bits = pixel_bits(psm);
        const std::uint32_t high = high_nibble(psm);
        const std::uint32_t wrap = kMemBytes * 2;
        const std::uint32_t per_row = (bits == 8 || bits == 4) && layout == psm
                                          ? std::max<std::uint32_t>(bw / 2, 1) : bw;
        const std::uint32_t xmask = static_cast<std::uint32_t>(t.pw - 1);
        for (int y = 0; y < h; ++y) {
            const std::uint32_t* row = &t.off[static_cast<std::size_t>(y & (t.ph - 1)) << t.pw_shift];
            const std::uint32_t page_row = (static_cast<std::uint32_t>(y) >> t.ph_shift) * per_row;
            for (int x = 0; x < w; ++x) {
                const std::uint32_t page = page_row + (static_cast<std::uint32_t>(x) >> t.pw_shift);
                const std::uint32_t nib =
                    ((bp + page * 32) * 512 + row[static_cast<std::uint32_t>(x) & xmask] + high) % wrap;
#if !defined(OPENRAC_XBOX)
                static const bool check = std::getenv("OPENRAC_GSVIEW_CHECK") != nullptr;
                if (check && nib != nibble(psm, x, y, bp, bw)) {
                    std::fprintf(stderr, "read_rect: psm %u bp %u bw %u (%d,%d): %u, not %u\n", psm, bp, bw, x,
                                 y, nib, nibble(psm, x, y, bp, bw));
                    std::abort();
                }
#endif
                each(x, y, get(psm, nib));
            }
        }
    }

    void touch(std::uint32_t nib) {
        page_gen[(nib / 2) / kGenBytes] = gen;
    }

    // Writes a pixel; its page counts as changed only when the pixel did (the game re-sends the
    // same textures every frame).
    void put(std::uint8_t psm, std::uint32_t nib, std::uint32_t value) {
        const std::uint32_t at = nib / 2;
        const int bits = pixel_bits(psm);
        if (bits == 0) {
            return;
        }
        const std::uint32_t mask = bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1;
        if (get(psm, nib) == (value & mask)) {
            return;
        }
        switch (bits) {
            case 32:
                std::memcpy(&bytes[at], &value, 4);
                break;
            case 24:
                std::memcpy(&bytes[at], &value, 3);
                break;
            case 16: {
                const std::uint16_t v = static_cast<std::uint16_t>(value);
                std::memcpy(&bytes[at], &v, 2);
                break;
            }
            case 8:
                bytes[at] = static_cast<std::uint8_t>(value);
                break;
            case 4:
                if (nib & 1) {
                    bytes[at] = static_cast<std::uint8_t>((bytes[at] & 0x0F) | ((value & 0xF) << 4));
                } else {
                    bytes[at] = static_cast<std::uint8_t>((bytes[at] & 0xF0) | (value & 0xF));
                }
                break;
            default:
                return;
        }
        touch(nib);
    }

    std::uint32_t get(std::uint8_t psm, std::uint32_t nib) const {
        const std::uint32_t at = nib / 2;
        std::uint32_t v = 0;
        switch (pixel_bits(psm)) {
            case 32:
                std::memcpy(&v, &bytes[at], 4);
                return v;
            case 24:
                std::memcpy(&v, &bytes[at], 3);
                return v;
            case 16: {
                std::uint16_t h = 0;
                std::memcpy(&h, &bytes[at], 2);
                return h;
            }
            case 8:
                return bytes[at];
            case 4:
                return (nib & 1) ? (bytes[at] >> 4) : (bytes[at] & 0xF);
            default:
                return 0;
        }
    }

    // The newest write to the pages between nibbles `from` and `to` (inclusive, wrapping).
    std::uint32_t newest(std::uint32_t from, std::uint32_t to) const {
        std::uint32_t p = (from / 2) / kGenBytes;
        const std::uint32_t last = (to / 2) / kGenBytes;
        std::uint32_t g = 0;
        for (std::uint32_t n = 0; n < kPages; ++n) {
            g = std::max(g, page_gen[p]);
            if (p == last) {
                break;
            }
            p = (p + 1) % kPages;
        }
        return g;
    }
};

// A host-to-local transfer in progress (BITBLTBUF, TRXPOS, TRXREG, then TRXDIR 0 and IMAGE data).
struct Transfer {
    bool active = false;
    std::vector<std::uint8_t> pending;  // the transfer's bytes so far (applied when complete)
    std::size_t expect = 0;
    std::size_t got = 0;   // bytes received
    void* last = nullptr;  // that last transfer (a LastUpload), while match is 1
    int match = -1;        // its bytes so far the same as the last transfer to its place: 1 yes,
                           // 0 no (they are in `pending`), -1 not looked at yet
    bool to_screen = false;  // into the memory of a screen drawn in
    std::uint32_t dbp = 0, dbw = 0;
    std::uint8_t dpsm = 0;
    int x0 = 0, y0 = 0, w = 0, h = 0;
    int x = 0, y = 0;
    std::vector<std::uint8_t> carry;  // bytes of a pixel split across two qwords
};

// One register context's state (PRIM.CTXT selects).
struct Context {
    u64 tex0 = 0, tex1 = 0, clamp = 0, xyoffset = 0, scissor = 0, alpha = 0, test = 0, frame = 0,
        zbuf = 0;
};

struct CachedTexture {
    Texture tex;
    std::uint32_t id = 0;
    std::string key;
    std::uint32_t made_at = 0;    // the memory's generation it was read at
    std::uint32_t last_used = 0;  // the frame that last drew with it
    std::uint64_t hash = 0;       // of its texels, to find a version read before
    std::uint32_t first = 0, last = 0, clut_first = 0, clut_last = 0;
    bool has_clut = false;
    // The hash of the bytes its pages (and its palette's) held when it was read; `fingerprinted`
    // when there is one (texture_lookup).
    std::uint64_t fingerprint = 0;
    bool fingerprinted = false;
};

struct Translator::Impl {
    Memory mem;
    Transfer trx;
    u64 bitbltbuf = 0, trxpos = 0, trxreg = 0;
    Context ctx[2];
    u64 prim = 0, prmodecont = 1, prmode = 0, texa = 0, fogcol = 0, texclut = 0;
    // The vertex registers.
    std::uint32_t rgba = 0x80808080u;
    float q = 1.0f, pending_q = 1.0f;
    float s = 0, t = 0;
    std::uint32_t uv_u = 0, uv_v = 0;
    std::uint32_t fog = 0;

    struct Queued {
        std::uint32_t x, y, z;
        std::uint32_t rgba;
        float s, t, q;
        std::uint32_t u, v;
    };
    Queued queue[3];
    int queued = 0;

    // Textures by id, and the ids of each key's versions (what decides the texels), the current one
    // last: a texture the game rewrites with the same texels again (a font uploaded three times a
    // frame) cycles through the ids it already has.
    std::unordered_map<std::uint32_t, CachedTexture> store;
    std::unordered_map<std::string, std::vector<std::uint32_t>> index;
    static constexpr std::size_t kVersionsPerKey = 8;
    std::uint32_t next_id = 1;
    std::uint32_t frame_no = 1;
    std::vector<std::uint32_t> evicted;

    // The current entry for `key`, or a new one when there is none.
    // The last two frames handed over: one may be waiting to be drawn, one being drawn, for many
    // of the game's ticks. A texture either may show keeps its texels: read over at once, the ends
    // of the messages' boxes flashed as the glint that came after them to the same memory (boot112).
    std::uint32_t handed[2] = {0, 0};

    bool spare(const CachedTexture& c) const {
        return c.last_used < handed[0] && c.last_used != frame_no;
    }

    CachedTexture& current(const std::string& key) {
        std::vector<std::uint32_t>& ids = index[key];
        if (!ids.empty()) {
            return store[ids.back()];
        }
        CachedTexture c;
        c.id = next_id++;
        c.key = key;
        ids.push_back(c.id);
        return store[c.id] = std::move(c);
    }

    // After `key`'s texels were read again into `texels` (hash `h`): the version that holds them.
    // One read before with the same texels is reused; else the current one is overwritten, unless
    // a draw of this frame used it (that draw keeps its texels), when a new version is made.
    CachedTexture& version_for(const std::string& key, std::uint64_t h, std::vector<std::uint32_t>& texels,
                               int w, int hgt) {
        std::vector<std::uint32_t>& ids = index[key];
        for (std::size_t i = 0; i < ids.size(); ++i) {
            CachedTexture& c = store[ids[i]];
            if (c.made_at != 0 && c.hash == h && c.tex.width == w && c.tex.height == hgt
                && (c.tex.rgba.empty() || c.tex.rgba == texels)) {  // let go once sent: the hash's word

                // Current again.
                const std::uint32_t id = ids[i];
                ids.erase(ids.begin() + static_cast<std::ptrdiff_t>(i));
                ids.push_back(id);
                return c;
            }
        }
        CachedTexture* target = nullptr;
        if (!ids.empty() && spare(store[ids.back()])) {
            target = &store[ids.back()];
        } else {
            CachedTexture c;
            c.id = next_id++;
            c.key = key;
            if (!ids.empty()) {
                const CachedTexture& was = store[ids.back()];
                c.first = was.first;
                c.last = was.last;
                c.clut_first = was.clut_first;
                c.clut_last = was.clut_last;
                c.has_clut = was.has_clut;
            }
            ids.push_back(c.id);
            target = &(store[c.id] = std::move(c));
            // Too many versions: the oldest one no draw of this frame uses goes.
            if (ids.size() > kVersionsPerKey) {
                for (std::size_t i = 0; i + 1 < ids.size(); ++i) {
                    auto it = store.find(ids[i]);
                    if (it != store.end() && spare(it->second)) {
                        evicted.push_back(ids[i]);
                        store.erase(it);
                        forget_memo();
                        ids.erase(ids.begin() + static_cast<std::ptrdiff_t>(i));
                        break;
                    }
                }
            }
        }
        target->tex.width = w;
        target->tex.height = hgt;
        target->tex.rgba.swap(texels);
        target->hash = h;
        ++target->tex.version;
        return *target;
    }

    // Drops the textures no draw used for a while.
    void evict() {
        for (auto it = store.begin(); it != store.end();) {
            if (it->second.last_used + 40 < frame_no && spare(it->second)) {
                auto ix = index.find(it->second.key);
                if (ix != index.end()) {
                    auto& ids = ix->second;
                    ids.erase(std::remove(ids.begin(), ids.end(), it->first), ids.end());
                    if (ids.empty()) {
                        index.erase(ix);
                    }
                }
                evicted.push_back(it->first);
                it = store.erase(it);
                forget_memo();
            } else {
                ++it;
            }
        }
    }

    // Off-screen targets ever drawn into (their FBPs), and the scale of the coordinates of a draw
    // that samples one (texture size over the target's).
    std::vector<std::uint32_t> offscreen_pages;
    // Full-width frames drawn with the picture's whole height: the screen's pages.
    std::vector<std::uint32_t> tall_pages;
    float uscale = 1.0f, vscale = 1.0f;
    std::uint32_t target_now = 0;

    struct Picture {
        int w, h;
        std::vector<std::uint32_t> rgba;
        std::uint32_t version;
    };
    std::unordered_map<std::uint32_t, Picture> pictures;
    std::uint32_t picture_version = 1;

    // Screen targets: frame buffer pages a full-width FRAME draws into this frame.
    // Each with the memory it takes and the last frame drawn in it. One not drawn in for a while is
    // memory for pictures again: the intro movie's buffer kept its place for good, and every picture
    // the game put there later (the quick select's disc and marker) was taken for a copy of the screen.
    struct ScreenPage {
        std::uint32_t page = 0, pages = 0, last = 0;
        bool holds(std::uint32_t block) const { return block >= page * 32 && block < (page + pages) * 32; }
    };
    static constexpr std::uint32_t kScreenPageFrames = 60;
    std::vector<ScreenPage> screen_pages;

    void forget_screens() {
        std::erase_if(screen_pages, [this](const ScreenPage& sp) {
            if (sp.last + kScreenPageFrames >= frame_no) {
                return false;
            }
            std::erase(tall_pages, sp.page);
            return true;
        });
    }
    // Pictures put straight into a screen's memory this frame (the pause menu puts the picture it
    // kept of the level back, page by page, each frame): that screen's page, to be drawn as a
    // picture before the next primitive (screen_upload_draw), or ~0u.
    std::uint32_t screen_upload_page = ~0u;
    // Where those pictures' vertices are in this frame: they cover the whole of it, and how many lines
    // that is may only be known at its end (the first frame of a pause was drawn a fourteenth too tall, and
    // the picture jumped down and back).
    std::vector<std::size_t> whole_pictures;
    // The lines the game draws its picture in: the copy of the draw buffer into the display one
    // (left out) stretches them to the display's height (Ratchet & Clank: 416 to 448). Taken from
    // that copy each frame; 0 before it.
    int drawn_height = 0;
    // For a frame without that copy: the last one's lines and when it was.
    int last_height = 0;
    std::uint32_t last_height_frame = 0;

    Frame* out = nullptr;
    bool split_next = false;  // the next primitive starts a draw of its own (after a marker)
    // The widescreen picture (xbox_wide.h): whether this frame is one, and its markers' say.
    bool wide = false, wide_band = false, wide_side = false, wide_whole = false;

    // ---- Uploads ----

    // A transfer's place: where it goes and its whole size. (With five bits of its height only, a
    // picture 128 and one 256 high in one place were taken for one: the gadgets' help page, which has
    // both, worked them out pixel by pixel every frame.)
    struct PlaceKey {
        u64 at = 0;
        std::uint32_t h = 0;
        bool operator==(const PlaceKey&) const = default;
    };
    struct PlaceHash {
        std::size_t operator()(const PlaceKey& k) const {
            const u64 m = (k.at ^ (u64(k.h) << 53)) * 0x9E3779B97F4A7C15ull;
            return static_cast<std::size_t>(m >> 32);
        }
    };

    // The last transfer to each place (its parameters): its bytes, and its pages' generations
    // after it, so that the same bytes again into unchanged pages can be skipped.
    struct LastUpload {
        std::vector<std::uint8_t> bytes;
        std::uint64_t hash = 0;  // of `bytes`
        std::vector<std::pair<std::uint32_t, std::uint32_t>> pages;  // page, its generation
        std::uint32_t used = 0;                                      // the frame it was last sent
        // The pictures lately put in this place (a menu puts its fonts, frames and pictures in one
        // place by turns, every frame). From its second time on a picture's 256-byte blocks are kept
        // as they are in the memory, and copied there the next time, not worked out pixel by pixel.
        // Only of whole blocks.
        struct Cast {
            std::uint64_t hash = 0;
            std::uint32_t used = 0;
            std::vector<std::uint8_t> blocks;
            // Where in the game's memory it came from, how often it came unchanged, and its sixteen
            // partial sums (part_sum): once it has come long enough, one of them a time is enough to
            // know it by, not its whole hash.
            const std::uint8_t* from = nullptr;
            std::uint32_t times = 0;
            std::uint32_t parts[16] = {};
        };
        std::vector<Cast> casts;
        std::vector<std::uint32_t> block_at;
        // Into a screen's memory: how many bytes, and their sixteen sums, in place of the bytes (the
        // pause menu's background is most of a megabyte).
        // How often `bytes` came unchanged from `from`, and their sixteen sums once that is 32.
        const std::uint8_t* from = nullptr;
        std::uint32_t times = 0;
        std::uint32_t parts[16] = {};
        std::size_t screen_bytes = 0;
        std::uint32_t screen_parts[16] = {};
        // How often in a row another picture came that had not been here lately.
        std::uint32_t changed = 0;
    };
    std::unordered_map<PlaceKey, LastUpload, PlaceHash> last_uploads;
    std::size_t last_upload_bytes = 0;
    std::size_t block_bytes = 0;  // of LastUpload::casts, all of them: up to 512 KB
    std::vector<std::uint32_t> page_stamp = std::vector<std::uint32_t>(kPages, 0);
    std::uint32_t stamp = 0;
    std::vector<std::uint32_t> pages_seen;

    PlaceKey transfer_key() const {
        return {u64(trx.dbp & 0x3FFF) | (u64(trx.dbw & 0x3F) << 14) | (u64(trx.dpsm & 0x3F) << 20)
                    | (u64(trx.x0 & 0x7FF) << 26) | (u64(trx.y0 & 0x7FF) << 37) | (u64(trx.w & 0x7FF) << 48),
                static_cast<std::uint32_t>(trx.h)};
    }

    void write_pixels(const std::uint8_t* data, std::size_t bytes) {
        if (!trx.active || pixel_bits(trx.dpsm) == 0) {
            return;
        }
        if (trx.got == 0 && bytes >= trx.expect) {
            finish_transfer(data, trx.expect);  // all of it at once (Translator::upload)
            return;
        }
        // In pieces (a qword at a time from the list): compared with the last transfer to the same
        // place as they come, and kept only from the first difference (the game sends the same
        // ones every frame).
        if (trx.match < 0) {
            auto it = last_uploads.find(transfer_key());
            trx.match = it != last_uploads.end() && it->second.bytes.size() == trx.expect
                                && pages_unchanged(it->second) && !waits_on(trx) ? 1 : 0;
            trx.last = trx.match == 1 ? &it->second : nullptr;
        }
        const std::size_t take = std::min(bytes, trx.expect - trx.got);
        if (trx.match == 1) {
            LastUpload& lu = *static_cast<LastUpload*>(trx.last);
            if (std::memcmp(lu.bytes.data() + trx.got, data, take) == 0) {
                trx.got += take;
                if (trx.got >= trx.expect) {
                    lu.used = frame_no;
                    trx.active = false;
                    if (out) {
                        ++out->stats.uploads_same;
                    }
                }
                return;
            }
            trx.match = 0;
            trx.pending.reserve(trx.expect);
            trx.pending.assign(lu.bytes.begin(), lu.bytes.begin() + static_cast<std::ptrdiff_t>(trx.got));
        }
        if (trx.pending.empty()) {
            trx.pending.reserve(trx.expect);
        }
        trx.pending.insert(trx.pending.end(), data, data + take);
        trx.got += take;
        if (trx.got >= trx.expect) {
            std::vector<std::uint8_t> all = std::move(trx.pending);
            trx.pending.clear();
            finish_transfer(all.data(), trx.expect);
        }
    }

    bool pages_unchanged(const LastUpload& lu) const {
#if !defined(OPENRAC_XBOX)
        static const bool check = std::getenv("OPENRAC_GSVIEW_NOSKIP") != nullptr;  // to compare
        if (check) {
            return false;
        }
#endif
        for (const auto& pg : lu.pages) {
            if (mem.page_gen[pg.first] != pg.second) {
                return false;
            }
        }
        return true;
    }

    // ---- Frames that will not be shown ----
    //
    // The game's thread runs several ticks for each picture drawn; a list translated while the
    // picture has not taken the last frame yet is for nobody. Its uploads still count for the
    // frames after it, but only the last to each place does: they are kept, in order, and put in
    // the memory when a frame is to be shown (settle). Aridia's sand, animated by the processor,
    // was put there anew every tick: 7 ms of each (boot119).
    bool unseen = false;
    struct Later {
        PlaceKey key;
        Transfer trx;  // its place, nothing applied
        std::uint32_t first = 0, last = 0;  // the blocks it touches, bounds
        std::vector<std::uint8_t> bytes;
    };
    std::vector<Later> later;
    std::size_t later_bytes = 0;

    // The blocks (256 bytes) a transfer's rectangle may touch.
    static void blocks_of(const Transfer& t, std::uint32_t& first, std::uint32_t& last) {
        const std::uint8_t layout = layout_of(t.dpsm);
        const Memory::PageTable& pt = Memory::page_table(layout);
        const int bits = pixel_bits(t.dpsm);
        const std::uint32_t per_row = (bits == 8 || bits == 4) && layout == t.dpsm ? std::max<std::uint32_t>(t.dbw / 2, 1) : t.dbw;
        const std::uint32_t top = static_cast<std::uint32_t>(t.y0 / pt.ph), bottom = static_cast<std::uint32_t>((t.y0 + t.h - 1) / pt.ph);
        const std::uint32_t left = static_cast<std::uint32_t>(t.x0 / pt.pw), right = static_cast<std::uint32_t>((t.x0 + t.w - 1) / pt.pw);
        first = t.dbp + (top * per_row + left) * 32;
        last = t.dbp + (bottom * per_row + right) * 32 + 31;
        // Within one page, just the blocks it is in: Kerwan's small pictures lie one after another, and
        // with its page taken for touched each was kept for later for the sake of its neighbour, and
        // written again.
        if (first + 31 == last) {
            std::uint32_t low = 31, high = 0;
            for (int y = (t.y0 & (pt.ph - 1)) & ~7; y <= ((t.y0 + t.h - 1) & (pt.ph - 1)); y += 8) {
                for (int x = (t.x0 & (pt.pw - 1)) & ~7; x <= ((t.x0 + t.w - 1) & (pt.pw - 1)); x += 8) {
                    const std::uint32_t block = pt.off[(static_cast<std::size_t>(y) << pt.pw_shift) + x] / 512;
                    low = std::min(low, block);
                    high = std::max(high, block);
                }
            }
            last = first + high;
            first += low;
        }
    }

    // Whether something kept for later touches this transfer's place.
    bool waits_on(const Transfer& t) const {
        if (later.empty()) {
            return false;
        }
        std::uint32_t first, last;
        blocks_of(t, first, last);
        // (Past the memory's end the chip starts over: taken as touching everything.)
        return last >= kMemBytes / 256
               || std::any_of(later.begin(), later.end(), [&](const Later& l) {
                      return (first <= l.last && l.first <= last) || l.last >= kMemBytes / 256;
                  });
    }

    void keep_for_later(const std::uint8_t* data, std::size_t bytes) {
        const PlaceKey key = transfer_key();
        Later l;
        for (auto it = later.begin(); it != later.end(); ++it) {
            if (it->key == key) {  // written over whole by this one
                later_bytes -= it->bytes.size();
                l = std::move(*it);
                later.erase(it);
                break;
            }
        }
        l.key = key;
        l.trx = Transfer{};
        l.trx.active = true;
        l.trx.expect = trx.expect;
        l.trx.to_screen = trx.to_screen;
        l.trx.dbp = trx.dbp;
        l.trx.dbw = trx.dbw;
        l.trx.dpsm = trx.dpsm;
        l.trx.x0 = l.trx.x = trx.x0;
        l.trx.y0 = l.trx.y = trx.y0;
        l.trx.w = trx.w;
        l.trx.h = trx.h;
        blocks_of(l.trx, l.first, l.last);
        l.bytes.assign(data, data + bytes);
        later_bytes += bytes;
        later.push_back(std::move(l));
        trx.active = false;
    }

    // What was kept for later goes into the memory, in its order.
    void settle() {
        if (later.empty()) {
            return;
        }
        const bool was = std::exchange(unseen, false);
        const Transfer now = std::move(trx);
        std::vector<Later> all;
        all.swap(later);
        later_bytes = 0;
        for (Later& l : all) {
            trx = l.trx;
            finish_transfer(l.bytes.data(), l.bytes.size());
        }
        trx = now;
        unseen = was;
    }

    // A whole transfer: skipped when it is the same as the last one at its place and nothing has
    // written its pages since; else applied, and remembered.
    void finish_transfer(const std::uint8_t* data, std::size_t bytes) {
        const PlaceKey key = transfer_key();
        auto it = last_uploads.find(key);
        // Into a screen's memory: what shows is the kept picture (screen_upload_draw), and the pause
        // menu sends the same megabyte every tick. Sixteen bytes of each 256 are compared, others each
        // frame, so that sixteen frames see them all.
        if (trx.to_screen && it != last_uploads.end() && it->second.screen_bytes == bytes && pages_unchanged(it->second)
            && !waits_on(trx) && part_sum(data, bytes, frame_no & 15) == it->second.screen_parts[frame_no & 15]) {
            it->second.used = frame_no;
            trx.active = false;
            if (out) {
                ++out->stats.uploads_same;
            }
            return;
        }
#if !defined(OPENRAC_XBOX)
        static const bool check = std::getenv("OPENRAC_GSVIEW_NOSKIP") != nullptr;  // to compare
        if (check) {
            it = last_uploads.end();
        }
#endif
        // The same as the last many times, from the same place in the game's memory, and nothing has
        // written over it: known by a sixteenth of it, another each frame (part_sum).
        if (it != last_uploads.end() && bytes >= 4096 && it->second.from == data && it->second.times >= 32
            && it->second.bytes.size() == bytes && pages_unchanged(it->second) && !waits_on(trx)
            && part_sum(data, bytes, frame_no & 15) == it->second.parts[frame_no & 15]) {
            it->second.used = frame_no;
            trx.active = false;
            if (out) {
                ++out->stats.uploads_same;
            }
            return;
        }
        // One of the pictures kept here, sent from the same place in the game's memory as the last many
        // times: known by a sixteenth of it, another each frame.
        if (it != last_uploads.end() && !unseen && bytes >= 4096 && !waits_on(trx)) {
            LastUpload& lu = it->second;
            for (LastUpload::Cast& c : lu.casts) {
                if (c.from != data || c.times < 32 || c.blocks.size() != bytes || lu.block_at.size() * 256 != bytes
                    || part_sum(data, bytes, frame_no & 15) != c.parts[frame_no & 15]) {
                    continue;
                }
                trx.active = false;
                c.used = lu.used = frame_no;
                if (lu.hash == c.hash && pages_unchanged(lu)) {
                    if (out) {
                        ++out->stats.uploads_same;
                    }
                    return;
                }
                put_blocks(lu, c);
                // Its bytes are not looked at whole, so there are none to compare the next with.
                last_upload_bytes -= lu.bytes.size();
                lu.bytes.clear();
                lu.times = 0;
                lu.hash = c.hash;
                if (out) {
                    out->stats.upload_bytes += static_cast<std::uint32_t>(bytes);
                }
                return;
            }
        }
        // A place whose picture is another every time (moving water): put there with nothing remembered.
        // Now and then two in a row are, to see whether it still moves.
        if (it != last_uploads.end() && it->second.changed >= 16 && (++it->second.changed & 63) > 1 && !unseen
            && whole_blocks(trx, bytes) && !waits_on(trx)) {
            LastUpload& lu = it->second;
            last_upload_bytes -= lu.bytes.size();
            lu.bytes.clear();
            lu.hash = 0;
            lu.times = 0;
            lu.used = frame_no;
            ++stamp;
            pages_seen.clear();
            apply_pixels(data, bytes);
            if (out) {
                out->stats.upload_bytes += static_cast<std::uint32_t>(bytes);
            }
            return;
        }
        // For a frame nobody sees: later (up to 1 MB of it), unless it is what is there already.
        const bool waited_on = waits_on(trx);
        if (unseen && later_bytes + bytes > 1024 * 1024) {
            settle();
        } else if (unseen && (waited_on || it == last_uploads.end() || it->second.bytes.size() != bytes
                              || std::memcmp(it->second.bytes.data(), data, bytes) != 0 || !pages_unchanged(it->second))) {
            keep_for_later(data, bytes);
            return;
        }
        it = last_uploads.find(key);  // (settle may have moved it)
        const bool again = it != last_uploads.end() && it->second.bytes.size() == bytes
                           && std::memcmp(it->second.bytes.data(), data, bytes) == 0;
        const std::uint64_t h = again ? it->second.hash : hash_bytes(data, bytes);
        if (again) {
            bool same = true;
            for (const auto& pg : it->second.pages) {
                same = same && mem.page_gen[pg.first] == pg.second;
            }
            if (same) {
                LastUpload& lu = it->second;
                lu.changed = 0;
                lu.times = lu.from == data ? lu.times + 1 : 0;
                lu.from = data;
                if (lu.times == 32) {
                    for (std::uint32_t k = 0; k < 16; ++k) {
                        lu.parts[k] = part_sum(data, bytes, k);
                    }
                }
                it->second.used = frame_no;
                trx.active = false;
                if (out) {
                    ++out->stats.uploads_same;
                }
                return;
            }
        }
        LastUpload::Cast* cast = nullptr;
        if (it != last_uploads.end()) {
            for (LastUpload::Cast& c : it->second.casts) {
                cast = c.hash == h ? &c : cast;
            }
        }
        if (cast != nullptr && cast->blocks.size() == bytes && it->second.block_at.size() * 256 == bytes) {
            LastUpload& lu = it->second;
            lu.changed = 0;
            put_blocks(lu, *cast);
            // What the game keeps there now is this one: any other that came from there is not to be
            // known by its place any more (the menus read each page's picture into the same memory).
            for (LastUpload::Cast& c : lu.casts) {
                if (&c != cast && c.from == data) {
                    c.from = nullptr;
                    c.times = 0;
                }
            }
            if (cast->from != data) {
                cast->from = data;
                cast->times = 0;
            }
            if (++cast->times == 32) {
                for (std::uint32_t k = 0; k < 16; ++k) {
                    cast->parts[k] = part_sum(data, bytes, k);
                }
            }
            if (!again) {
                last_upload_bytes += bytes - lu.bytes.size();
                lu.times = 0;
                lu.bytes.assign(data, data + bytes);
                lu.hash = h;
            }
            lu.used = cast->used = frame_no;
            trx.active = false;
            if (out) {
                out->stats.upload_bytes += static_cast<std::uint32_t>(bytes);
            }
            return;
        }
        ++stamp;
        pages_seen.clear();
        const Transfer place = trx;
        apply_pixels(data, bytes);
        if (out) {
            out->stats.upload_bytes += static_cast<std::uint32_t>(bytes);
        }
        // Remember it (small and medium transfers: the ones sent again and again).
        if (bytes <= 256 * 1024) {
            LastUpload& lu = last_uploads[key];
            lu.changed = cast != nullptr || place.to_screen ? 0 : lu.changed + 1;
            lu.times = 0;
            last_upload_bytes -= lu.bytes.size();
            lu.screen_bytes = place.to_screen ? bytes : 0;
            if (place.to_screen) {
                std::vector<std::uint8_t>().swap(lu.bytes);
                for (std::uint32_t k = 0; k < 16; ++k) {
                    lu.screen_parts[k] = part_sum(data, bytes, k);
                }
            } else {
                lu.bytes.assign(data, data + bytes);
            }
            lu.hash = h;
            last_upload_bytes += lu.bytes.size();
            lu.pages.clear();
            for (std::uint32_t pg : pages_seen) {
                lu.pages.emplace_back(pg, mem.page_gen[pg]);
            }
            lu.used = frame_no;
            if (!place.to_screen) {
                for (LastUpload::Cast& c : lu.casts) {
                    if (c.from == data) {
                        c.from = nullptr;
                        c.times = 0;
                    }
                }
                keep_cast(lu, h, place, bytes);
            }
        }
    }

    // A sum over sixteen bytes of each 256, a different sixteen from one 256 to the next (k: where they
    // start). Always the same sixteen were one column of a picture 256 wide, and the right-hand columns
    // of the menus' pictures are empty in all of them: boot139 took one picture for another there.
    static std::uint32_t part_sum(const std::uint8_t* data, std::size_t bytes, std::uint32_t k) {
        std::uint32_t h = 0x811C9DC5u + k;
        std::uint32_t row = k;
        for (std::size_t block = 0; block + 256 <= bytes; block += 256, row += 7) {
            std::uint32_t w[4];
            std::memcpy(w, data + block + (row & 15) * 16, 16);
            h = (std::rotl(h, 5) ^ w[0]) * 0x9E3779B1u;
            h = (std::rotl(h, 5) ^ w[1]) * 0x85EBCA77u;
            h = (std::rotl(h, 5) ^ w[2]) * 0xC2B2AE3Du;
            h = (std::rotl(h, 5) ^ w[3]) * 0x27D4EB2Fu;
        }
        return h;
    }

    // Its second time here: its blocks kept. Its first: its hash, for the oldest of eight.
    void keep_cast(LastUpload& lu, std::uint64_t h, const Transfer& place, std::size_t bytes) {
        for (LastUpload::Cast& c : lu.casts) {
            if (c.hash == h) {
                c.used = frame_no;
                take_blocks(lu, c, place, bytes);
                return;
            }
        }
        if (lu.casts.size() >= 8) {
            auto old = std::min_element(lu.casts.begin(), lu.casts.end(),
                                        [](const LastUpload::Cast& a, const LastUpload::Cast& b) { return a.used < b.used; });
            block_bytes -= old->blocks.size();
            lu.casts.erase(old);
        }
        LastUpload::Cast now;
        now.hash = h;
        now.used = frame_no;
        lu.casts.push_back(std::move(now));
    }

    // The blocks a transfer just put in the memory, when it is made of whole ones (LastUpload::casts).
    void take_blocks(LastUpload& lu, LastUpload::Cast& c, const Transfer& t, std::size_t bytes) {
        const int bits = pixel_bits(t.dpsm);
        if (layout_of(t.dpsm) != t.dpsm || (bits != 4 && bits != 8 && bits != 16 && bits != 32)) {
            return;
        }
        const int bw = bits == 4 ? 32 : bits == 32 ? 8 : 16, bh = bits <= 8 ? 16 : 8;
        if (t.x0 % bw != 0 || t.w % bw != 0 || t.y0 % bh != 0 || t.h % bh != 0
            || bytes != static_cast<std::size_t>(t.w) * t.h * bits / 8 || block_bytes - c.blocks.size() + bytes > 512 * 1024) {
            return;
        }
        lu.block_at.clear();
        for (int y = t.y0; y < t.y0 + t.h; y += bh) {
            for (int x = t.x0; x < t.x0 + t.w; x += bw) {
                lu.block_at.push_back((Memory::nibble_fast(t.dpsm, x, y, t.dbp, t.dbw) / 2) & (kMemBytes - 1) & ~255u);
            }
        }
        block_bytes -= c.blocks.size();
        c.blocks.resize(lu.block_at.size() * 256);
        block_bytes += c.blocks.size();
        for (std::size_t i = 0; i < lu.block_at.size(); ++i) {
            std::memcpy(&c.blocks[i * 256], &mem.bytes[lu.block_at[i]], 256);
        }
    }

    // The same transfer again, from them: the memory, its generations and the transfer's pages as
    // apply_pixels would leave them.
    void put_blocks(LastUpload& lu, const LastUpload::Cast& c) {
        ++mem.gen;
        for (std::size_t i = 0; i < lu.block_at.size(); ++i) {
            std::uint8_t* to = &mem.bytes[lu.block_at[i]];
            if (std::memcmp(to, &c.blocks[i * 256], 256) != 0) {
                std::memcpy(to, &c.blocks[i * 256], 256);
                mem.page_gen[lu.block_at[i] / kGenBytes] = mem.gen;
            }
        }
        ++mem.gen;
        for (auto& pg : lu.pages) {
            pg.second = mem.page_gen[pg.first];
        }
    }

    // Forgets transfers not sent for a while.
    void forget_uploads() {
        for (auto it = last_uploads.begin(); it != last_uploads.end();) {
            if (it->second.used + 120 < frame_no && &it->second != trx.last) {
                last_upload_bytes -= it->second.bytes.size();
                for (const LastUpload::Cast& c : it->second.casts) {
                    block_bytes -= c.blocks.size();
                }
                it = last_uploads.erase(it);
            } else {
                ++it;
            }
        }
    }

    void see_page(std::uint32_t nib) {
        const std::uint32_t pg = (nib / 2) / kGenBytes;
        if (page_stamp[pg] != stamp) {
            page_stamp[pg] = stamp;
            pages_seen.push_back(pg);
        }
    }

    // apply_pixels for whole 4, 8, 16 and 32-bit pixels from a row's start, the menus' fonts and
    // pictures and the levels' moving textures: a row at a time, the part in each of the chip's pages
    // through that page's table alone.
    void apply_rows(const std::uint8_t* data, std::size_t bytes, int bits) {
        const std::size_t step = static_cast<std::size_t>(bits / 8);  // 0: two pixels to a byte
        const Memory::PageTable& t = Memory::page_table(trx.dpsm);
        const std::uint32_t per_row = bits <= 8 ? std::max<std::uint32_t>(trx.dbw / 2, 1) : trx.dbw;
        const int xmask = t.pw - 1;
        std::size_t left = step != 0 ? bytes / step : bytes * 2;
        std::uint32_t seen = ~0u;
        while (left != 0 && trx.y < trx.y0 + trx.h) {
            const std::uint32_t* row = &t.off[static_cast<std::size_t>(trx.y & (t.ph - 1)) << t.pw_shift];
            const std::uint32_t page_row = (static_cast<std::uint32_t>(trx.y) >> t.ph_shift) * per_row;
            const int end = trx.x0 + static_cast<int>(std::min<std::size_t>(left, static_cast<std::size_t>(trx.w)));
            for (int x = trx.x0; x < end;) {
                const int stop = std::min(end, (x | xmask) + 1);
                const std::uint32_t base = (trx.dbp + (page_row + (static_cast<std::uint32_t>(x) >> t.pw_shift)) * 32) * 256;
                if (bits == 4) {
                    for (; x < stop; x += 2, ++data) {
                        for (int k = 0; k < 2; ++k) {
                            const std::uint32_t nib = row[(x + k) & xmask];
                            const std::uint32_t at = (base + (nib >> 1)) & (kMemBytes - 1);
                            const std::uint32_t pg = at / kGenBytes;
                            const int up = static_cast<int>(nib & 1) * 4;
                            const std::uint8_t now = static_cast<std::uint8_t>(
                                (mem.bytes[at] & (0xF0 >> up)) | (((*data >> (k * 4)) & 0xF) << up)
                            );
                            if (pg != seen) {
                                see_page(at * 2);
                                seen = pg;
                            }
                            if (mem.bytes[at] != now) {
                                mem.bytes[at] = now;
                                mem.page_gen[pg] = mem.gen;
                            }
                        }
                    }
                    continue;
                }
                for (; x < stop; ++x, data += step) {
                    const std::uint32_t at = (base + (row[x & xmask] >> 1)) & (kMemBytes - 1);
                    const std::uint32_t pg = at / kGenBytes;
                    if (pg != seen) {
                        see_page(at * 2);
                        seen = pg;
                    }
                    if (bits == 8) {
                        if (mem.bytes[at] != *data) {
                            mem.bytes[at] = *data;
                            mem.page_gen[pg] = mem.gen;
                        }
                    } else if (bits == 16) {
                        std::uint16_t was, now;
                        std::memcpy(&was, &mem.bytes[at], 2);
                        std::memcpy(&now, data, 2);
                        if (was != now) {
                            std::memcpy(&mem.bytes[at], &now, 2);
                            mem.page_gen[pg] = mem.gen;
                        }
                    } else {
                        std::uint32_t was, now;
                        std::memcpy(&was, &mem.bytes[at], 4);
                        std::memcpy(&now, data, 4);
                        if (was != now) {
                            std::memcpy(&mem.bytes[at], &now, 4);
                            mem.page_gen[pg] = mem.gen;
                        }
                    }
                }
            }
            left -= static_cast<std::size_t>(end - trx.x0);
            if (end == trx.x0 + trx.w) {
                ++trx.y;
            } else {
                trx.x = end;
            }
        }
        if (trx.y >= trx.y0 + trx.h) {
            trx.active = false;
        }
        ++mem.gen;
    }

    // apply_pixels for a whole 8-bit picture of whole blocks (the levels' moving textures, sent every
    // frame): a block at a time, put in the chip's order first and compared as one.
    void apply_blocks8(const std::uint8_t* data) {
        const std::uint8_t* at = Memory::block8();
        std::uint32_t block[64];
        std::uint8_t* const put = reinterpret_cast<std::uint8_t*>(block);
        for (int by = 0; by < trx.h; by += 16) {
            for (int bx = 0; bx < trx.w; bx += 16) {
                const std::uint32_t nib = Memory::nibble_fast(trx.dpsm, trx.x0 + bx, trx.y0 + by, trx.dbp, trx.dbw);
                const std::uint32_t to = (nib / 2) & (kMemBytes - 1) & ~255u;
                const std::uint8_t* from = data + static_cast<std::size_t>(by) * static_cast<std::size_t>(trx.w) + bx;
                const std::uint8_t* k = at;
                for (int y = 0; y < 16; ++y, from += trx.w, k += 16) {
                    for (int x = 0; x < 16; x += 4) {
                        std::uint32_t four;
                        std::memcpy(&four, from + x, 4);
                        put[k[x]] = static_cast<std::uint8_t>(four);
                        put[k[x + 1]] = static_cast<std::uint8_t>(four >> 8);
                        put[k[x + 2]] = static_cast<std::uint8_t>(four >> 16);
                        put[k[x + 3]] = static_cast<std::uint8_t>(four >> 24);
                    }
                }
                see_page(nib);
                if (std::memcmp(&mem.bytes[to], put, 256) != 0) {
                    std::memcpy(&mem.bytes[to], put, 256);
                    mem.page_gen[to / kGenBytes] = mem.gen;
                }
            }
        }
        trx.y = trx.y0 + trx.h;
        trx.active = false;
        ++mem.gen;
    }

    // The same for a 32-bit picture (Kerwan's water, 64x64, another every tick): blocks of 8x8.
    void apply_blocks32(const std::uint8_t* data) {
        const std::uint8_t* at = Memory::block32();
        std::uint32_t put[64];
        const std::size_t row = static_cast<std::size_t>(trx.w) * 4;
        for (int by = 0; by < trx.h; by += 8) {
            for (int bx = 0; bx < trx.w; bx += 8) {
                const std::uint32_t nib = Memory::nibble_fast(trx.dpsm, trx.x0 + bx, trx.y0 + by, trx.dbp, trx.dbw);
                const std::uint32_t to = (nib / 2) & (kMemBytes - 1) & ~255u;
                const std::uint8_t* from = data + static_cast<std::size_t>(by) * row + static_cast<std::size_t>(bx) * 4;
                const std::uint8_t* k = at;
                for (int y = 0; y < 8; ++y, from += row, k += 8) {
                    std::uint32_t w[8];
                    std::memcpy(w, from, 32);
                    for (int x = 0; x < 8; ++x) {
                        put[k[x]] = w[x];
                    }
                }
                see_page(nib);
                if (std::memcmp(&mem.bytes[to], put, 256) != 0) {
                    std::memcpy(&mem.bytes[to], put, 256);
                    mem.page_gen[to / kGenBytes] = mem.gen;
                }
            }
        }
        trx.y = trx.y0 + trx.h;
        trx.active = false;
        ++mem.gen;
    }

    // Whether a transfer is one of whole blocks, as apply_blocks8 and apply_blocks32 take it.
    static bool whole_blocks(const Transfer& t, std::size_t bytes) {
        const std::size_t pixels = static_cast<std::size_t>(t.w) * static_cast<std::size_t>(t.h);
        const int all = t.x0 | t.y0 | t.w | t.h;
        return (t.dpsm == gs::kPsmt8 && (all & 15) == 0 && bytes == pixels)
               || (t.dpsm == gs::kPsmct32 && (all & 7) == 0 && bytes == pixels * 4);
    }

    void apply_pixels(const std::uint8_t* data, std::size_t bytes) {
        // Newer than any texture read before it: read at the count this left, a texture passed
        // for current after the next upload changed it (the help page's small text was drawn
        // with the big font's picture).
        ++mem.gen;
        const int bits = pixel_bits(trx.dpsm);
        if (trx.carry.empty() && trx.x == trx.x0 && layout_of(trx.dpsm) == trx.dpsm
            && (bits == 8 || (bits == 4 && trx.x0 % 2 == 0 && trx.w % 2 == 0) || (bits == 16 && bytes % 2 == 0)
                || (bits == 32 && bytes % 4 == 0))) {
            if (trx.y == trx.y0 && whole_blocks(trx, bytes)) {
                if (bits == 8) {
                    apply_blocks8(data);
                } else {
                    apply_blocks32(data);
                }
                return;
            }
            apply_rows(data, bytes, bits);
            return;
        }
        std::size_t i = 0;
        // A pixel split across qwords: finish it first (24-bit pixels).
        auto next_pixel = [&](std::uint32_t value) {
            if (trx.y < trx.y0 + trx.h) {
                const std::uint32_t nib = Memory::nibble_fast(trx.dpsm, trx.x, trx.y, trx.dbp, trx.dbw);
                see_page(nib);
                mem.put(trx.dpsm, nib, value);
            }
            if (++trx.x >= trx.x0 + trx.w) {
                trx.x = trx.x0;
                ++trx.y;
            }
        };
        if (bits == 4) {
            for (; i < bytes; ++i) {
                next_pixel(data[i] & 0xF);
                next_pixel(data[i] >> 4);
            }
        } else {
            const std::size_t step = static_cast<std::size_t>(bits / 8);
            std::vector<std::uint8_t>& c = trx.carry;
            for (; i < bytes; ++i) {
                c.push_back(data[i]);
                if (c.size() == step) {
                    std::uint32_t v = 0;
                    std::memcpy(&v, c.data(), step);
                    c.clear();
                    next_pixel(v);
                }
            }
        }
        if (trx.y >= trx.y0 + trx.h) {
            trx.active = false;
        }
        ++mem.gen;
    }

    void start_transfer(std::uint32_t dbp, std::uint32_t dbw, std::uint8_t dpsm, int x, int y,
                        int w, int h) {
        if (trx.active && !trx.pending.empty()) {  // the last one cut short: what came of it
            std::vector<std::uint8_t> part = std::move(trx.pending);
            settle();
            ++stamp;
            pages_seen.clear();
            apply_pixels(part.data(), part.size());
        }
#if !defined(OPENRAC_XBOX)
        if (const char* tr = std::getenv("OPENRAC_GSVIEW_TRACE"); tr != nullptr && static_cast<long>(frame_no) >= std::atol(tr)) {
            std::fprintf(stderr, "upload f%u dbp %u dbw %u psm %u at %d,%d %dx%d\n", frame_no, dbp, dbw, dpsm, x, y, w, h);
        }
#endif
        // Into a screen's frame buffer (32-bit): the picture shows, drawn before what comes next.
        bool to_screen = false;
        if (dpsm == gs::kPsmct32 || dpsm == gs::kPsmct24) {
            for (const ScreenPage& sp : screen_pages) {
                if (sp.holds(dbp)) {
                    screen_upload_page = sp.page;
                    to_screen = true;
                }
            }
        }
        trx = Transfer{};
        trx.to_screen = to_screen;
        trx.active = w > 0 && h > 0;
        trx.dbp = dbp;
        trx.dbw = dbw;
        trx.dpsm = dpsm;
        trx.x0 = trx.x = x;
        trx.y0 = trx.y = y;
        trx.w = w;
        trx.h = h;
        trx.expect = trx.active ? (static_cast<std::size_t>(w) * h * pixel_bits(dpsm) + 7) / 8 : 0;
        if (trx.expect == 0) {
            trx.active = false;
        }
    }

    // A local-to-local copy (TRXDIR 2), pixel by pixel.
    void copy_local() {
        settle();
        const auto b = gs::Bitbltbuf::decode(bitbltbuf);
        const auto p = gs::Trxpos::decode(trxpos);
        const auto r = gs::Trxreg::decode(trxreg);
        ++mem.gen;
        for (std::uint32_t yy = 0; yy < r.rrh; ++yy) {
            for (std::uint32_t xx = 0; xx < r.rrw; ++xx) {
                const std::uint32_t v = mem.get(
                    b.spsm, Memory::nibble_fast(b.spsm, p.ssax + xx, p.ssay + yy, b.sbp, b.sbw)
                );
                mem.put(b.dpsm, Memory::nibble_fast(b.dpsm, p.dsax + xx, p.dsay + yy, b.dbp, b.dbw), v);
            }
        }
        ++mem.gen;
    }

    // ---- Textures ----

    std::uint32_t clut_colour(std::uint8_t cpsm, std::uint32_t cbp, std::uint32_t index,
                              const gs::Texa& tx) const {
        // A CLUT is a 16-wide image (CSM1: 256 entries with bits 3 and 4 swapped).
        const std::uint32_t pos = renderer::csm1_position(index & 0xFF);
        const int x = static_cast<int>(pos % 16), y = static_cast<int>(pos / 16);
        if (cpsm == gs::kPsmct32 || cpsm == gs::kPsmct24) {
            return mem.get(gs::kPsmct32, Memory::nibble_fast(gs::kPsmct32, x, y, cbp, 1));
        }
        const std::uint32_t c16 = mem.get(cpsm, Memory::nibble_fast(cpsm, x, y, cbp, 1));
        return renderer::ct16_to_rgba(static_cast<std::uint16_t>(c16), tx);
    }

    // The last answers of texture_for, by TEX0 and TEXA: the same registers with nothing written
    // to the chip's memory and no picture changed since give the same texture, without forming
    // its key and looking it up again (every primitive asks).
    struct Memo {
        u64 tex0 = 0, texa = 0;
        std::uint32_t gen = 0, pic = 0;
        CachedTexture* c = nullptr;
    };
    Memo memo[64];

    void forget_memo() {
        for (Memo& m : memo) {
            m.c = nullptr;
        }
    }

    const CachedTexture* texture_for(u64 tex0_bits) {
        Memo& mm = memo[(tex0_bits ^ (tex0_bits >> 14) ^ (tex0_bits >> 37)) & 63];
        if (mm.c != nullptr && mm.tex0 == tex0_bits && mm.texa == texa && mm.gen == mem.gen
            && mm.pic == picture_version) {
            mm.c->last_used = frame_no;
            return mm.c;
        }
        const CachedTexture* found = texture_lookup(tex0_bits);
        mm.tex0 = tex0_bits;
        mm.texa = texa;
        mm.gen = mem.gen;
        mm.pic = picture_version;
        mm.c = const_cast<CachedTexture*>(found);
        return found;
    }

    const CachedTexture* texture_lookup(u64 tex0_bits) {
        const auto t0 = gs::Tex0::decode(tex0_bits);
        const int w = 1 << std::min<std::uint32_t>(t0.tw, 10);
        const int h = 1 << std::min<std::uint32_t>(t0.th, 10);
        const bool indexed = pixel_bits(t0.psm) <= 8 && pixel_bits(t0.psm) > 0;

        // A picture the port handed over at this block.
        if (auto p = pictures.find(t0.tbp0); p != pictures.end()) {
            const std::string key = "pic:" + std::to_string(t0.tbp0);
            CachedTexture* c = &current(key);
            if (c->hash != p->second.version) {
                std::vector<std::uint32_t> texels = p->second.rgba;
                c = &version_for(key, p->second.version, texels, p->second.w, p->second.h);
                c->made_at = mem.gen;
            }
            c->last_used = frame_no;
            return c;
        }

        // The key: what decides the texels.
        u64 k = tex0_bits & ((u64{1} << 35) - 1);  // TBP0, TBW, PSM, TW, TH
        u64 k2 = 0;
        if (indexed) {
            k2 = (tex0_bits >> 37) & ((u64{1} << 24) - 1);  // CBP, CPSM, CSM, CSA
        }
        if (t0.psm == gs::kPsmct24 || t0.psm == gs::kPsmct16 || t0.psm == gs::kPsmct16s || indexed) {
            k2 |= (texa & 0xFF80FFull) << 24;
        }
        char kb[64];
        std::snprintf(kb, sizeof(kb), "%llx:%llx", static_cast<unsigned long long>(k),
                      static_cast<unsigned long long>(k2));
        const std::string key = kb;
        CachedTexture* c = &current(key);
        if (c->first == 0 && c->last == 0) {
            c->first = Memory::nibble_fast(t0.psm, 0, 0, t0.tbp0, t0.tbw);
            c->last = Memory::nibble_fast(t0.psm, w - 1, h - 1, t0.tbp0, t0.tbw);
            // The whole rectangle's pages: the corners' nibbles bound a buffer's pages in order.
            c->last = std::max(c->last, Memory::nibble_fast(t0.psm, w - 1, 0, t0.tbp0, t0.tbw));
            c->last = std::max(c->last, Memory::nibble_fast(t0.psm, 0, h - 1, t0.tbp0, t0.tbw));
            c->has_clut = indexed;
            if (indexed) {
                c->clut_first = Memory::nibble_fast(gs::kPsmct32, 0, 0, t0.cbp, 1);
                c->clut_last = Memory::nibble_fast(gs::kPsmct32, 15, 15, t0.cbp, 1);
            }
        }
        std::uint32_t newest = mem.newest(c->first, c->last);
        if (c->has_clut) {
            newest = std::max(newest, mem.newest(c->clut_first, c->clut_last));
        }
        if (c->made_at != 0 && newest <= c->made_at) {
            c->last_used = frame_no;
            return c;
        }

        // Its pages written since: the bytes they hold now, hashed. A version read from the same
        // bytes before is current again, without reading its texels back (the menus put a font,
        // a frame and a picture in the same place one after another, every frame).
        std::uint64_t fp = 0;
#if !defined(OPENRAC_XBOX)
        static const bool no_fp = std::getenv("OPENRAC_GSVIEW_NOFP") != nullptr;  // to compare
#else
        static const bool no_fp = false;
#endif
        const bool fingerprinted = !no_fp && range_hash(c->first, c->last, fp)
                                   && (!c->has_clut || range_hash(c->clut_first, c->clut_last, fp));
        if (fingerprinted) {
            std::vector<std::uint32_t>& ids = index[key];
            for (std::size_t i = 0; i < ids.size(); ++i) {
                auto sv = store.find(ids[i]);
                if (sv == store.end() || sv->second.made_at == 0 || !sv->second.fingerprinted || sv->second.fingerprint != fp) {
                    continue;
                }
                const std::uint32_t id = ids[i];
                ids.erase(ids.begin() + static_cast<std::ptrdiff_t>(i));
                ids.push_back(id);
                sv->second.made_at = mem.gen;
                sv->second.last_used = frame_no;
                if (out) {
                    ++out->stats.textures_known;
                }
                return &sv->second;
            }
        }
        if (out) {
            ++out->stats.textures_read;
        }
#if !defined(OPENRAC_XBOX)
        if (const char* tr = std::getenv("OPENRAC_GSVIEW_TRACE"); tr != nullptr && static_cast<long>(frame_no) >= std::atol(tr)) {
            std::fprintf(stderr, "read f%u key %s %dx%d psm %u span %u bytes fingerprinted %d versions %zu\n", frame_no, key.c_str(), w, h,
                         t0.psm, (c->last - c->first) / 2, fingerprinted ? 1 : 0, index[key].size());
        }
#endif

        // Read it back.
        const gs::Texa tx = gs::Texa::decode(texa);
        std::uint32_t palette[256];
        if (indexed) {
            const int entries = pixel_bits(t0.psm) == 4 ? 16 : 256;
            const std::uint32_t base = pixel_bits(t0.psm) == 4 ? t0.csa * 16 : 0;
            for (int i = 0; i < entries; ++i) {
                palette[i] = clut_colour(t0.cpsm, t0.cbp, base + i, tx);
            }
        }
        std::vector<std::uint32_t> texels(static_cast<std::size_t>(w) * h, 0);
        std::uint64_t hash = 1469598103934665603ull;
        // (An 8-bit one of whole blocks: a block at a time, and known by its indices and colours, a
        // quarter of its texels.)
        const bool blocks8 = t0.psm == gs::kPsmt8 && ((w | h) & 15) == 0;
        if (blocks8) {
            const std::uint8_t* at = Memory::block8();
            for (std::uint32_t& p : palette) {
                p = (p & 0xFFFFFF) | (std::min<std::uint32_t>((p >> 24) * 2, 255) << 24);
            }
            hash = hash_bytes(reinterpret_cast<const std::uint8_t*>(palette), sizeof palette, hash);
            for (int by = 0; by < h; by += 16) {
                for (int bx = 0; bx < w; bx += 16) {
                    const std::uint32_t from =
                        (Memory::nibble_fast(t0.psm, bx, by, t0.tbp0, t0.tbw) / 2) & (kMemBytes - 1) & ~255u;
                    const std::uint8_t* block = &mem.bytes[from];
                    std::uint32_t* to = &texels[static_cast<std::size_t>(by) * w + bx];
                    const std::uint8_t* k = at;
                    hash = hash_bytes(block, 256, hash);
                    for (int y = 0; y < 16; ++y, to += w, k += 16) {
                        for (int x = 0; x < 16; ++x) {
                            to[x] = palette[block[k[x]]];
                        }
                    }
                }
            }
        } else if ((t0.psm == gs::kPsmct32 || t0.psm == gs::kPsmct24) && ((w | h) & 7) == 0) {
            const std::uint8_t* at = Memory::block32();
            const bool rgb = t0.psm == gs::kPsmct24;
            const std::uint32_t solid = std::min<std::uint32_t>(std::uint32_t{tx.ta0} * 2, 255) << 24;
            for (int by = 0; by < h; by += 8) {
                for (int bx = 0; bx < w; bx += 8) {
                    std::uint32_t block[64];
                    std::memcpy(block, &mem.bytes[(Memory::nibble_fast(t0.psm, bx, by, t0.tbp0, t0.tbw) / 2) & (kMemBytes - 1) & ~255u], 256);
                    std::uint32_t* to = &texels[static_cast<std::size_t>(by) * w + bx];
                    const std::uint8_t* k = at;
                    for (int y = 0; y < 8; ++y, to += w, k += 8) {
                        for (int x = 0; x < 8; ++x) {
                            const std::uint32_t v = block[k[x]], c = v & 0xFFFFFF;
                            to[x] = c | (rgb ? (tx.aem && c == 0 ? 0u : solid)
                                             : (v & 0x80000000u) != 0 ? 0xFF000000u : (v & 0x7F000000u) << 1);
                        }
                    }
                }
            }
            hash = hash_bytes(reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * 4, hash);
        } else {
        mem.read_rect(t0.psm, t0.tbp0, t0.tbw, w, h, [&](int x, int y, std::uint32_t v) {
                std::uint32_t colour;
                if (indexed) {
                    colour = palette[v & (pixel_bits(t0.psm) == 4 ? 0xF : 0xFF)];
                } else if (t0.psm == gs::kPsmct24) {
                    colour = (v & 0xFFFFFF)
                             | (tx.aem && (v & 0xFFFFFF) == 0 ? 0u : std::uint32_t{tx.ta0} << 24);
                } else if (pixel_bits(t0.psm) == 16) {
                    colour = renderer::ct16_to_rgba(static_cast<std::uint16_t>(v), tx);
                } else {
                    colour = v;
                }
                // The chip's alpha (0x80 opaque) doubled for the backends.
                const std::uint32_t a = std::min<std::uint32_t>((colour >> 24) * 2, 255);
                const std::uint32_t out_texel = (colour & 0xFFFFFF) | (a << 24);
                texels[static_cast<std::size_t>(y) * w + x] = out_texel;
        });
        hash = hash_bytes(reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * 4, hash);
        }
        // The game's PlayStation buttons and memory card icon become the Xbox's.
        if (indexed) {
            put_icons(texels, w, h);
        }
        const std::uint32_t first = c->first, last = c->last, cf = c->clut_first, cl = c->clut_last;
        const bool hc = c->has_clut;
        c = &version_for(key, hash, texels, w, h);
        c->first = first;
        c->last = last;
        c->clut_first = cf;
        c->clut_last = cl;
        c->has_clut = hc;
        c->made_at = mem.gen;
        c->last_used = frame_no;
        c->fingerprint = fp;
        c->fingerprinted = fingerprinted;
        return c;
    }

    // Hashes the chip's memory between nibbles `from` and `to` into `h`: false (and nothing
    // hashed) when the span wraps or is over 256 KB (a big texture is read back as before).
    bool range_hash(std::uint32_t from, std::uint32_t to, std::uint64_t& h) const {
        const std::uint32_t a = (from / 2) & ~3u, b = (to / 2) | 3u;
        if (b < a || b - a >= 256 * 1024 || b >= kMemBytes) {
            return false;
        }
        h = hash_bytes(mem.bytes.data() + a, b - a + 1, h ^ (std::uint64_t{a} << 1));
        return true;
    }

    // ---- Drawing ----

    Context& context() { return ctx[(prim >> 9) & 1]; }

    bool prim_attr(int bit) const {
        // PRMODECONT.AC = 1: attributes from PRIM; else from PRMODE.
        const u64 src = (prmodecont & 1) ? prim : prmode;
        return ((src >> bit) & 1) != 0;
    }

    DrawState state_now(bool& skip) {
        Context& cx = context();
        DrawState st;
        skip = false;
        const auto fr = gs::Frame::decode(cx.frame);
        const auto sc = gs::Scissor::decode(cx.scissor);
        const auto te = gs::Test::decode(cx.test);
        const auto zb = gs::Zbuf::decode(cx.zbuf);

        // A narrow target, or a full-width one with a short scissor (the save screen's 512 x 128
        // panels), is an off-screen picture (the menu's panels): drawn into a target of its own,
        // which a later texture at its address samples. The screen's draws have the picture's
        // whole height.
        target_now = 0;
        const bool narrow = fr.fbw * 64 < static_cast<std::uint32_t>(out->width);
        // A picture as tall as the screen has to fit the chip's memory (512 pages; 8 across, 32 rows
        // a page at 32 bits, 64 at 16): a full scissor left set over a panel's page near the end of
        // it made that page the screen's for good, and the vendor's monitors, whose panels are
        // there, stayed black with their contents drawn over the screen (boot109).
        const std::uint32_t rows_a_page = static_cast<int>(fr.psm) <= 1 ? 32 : 64;
        const bool fits = fr.fbp + fr.fbw * (257 / rows_a_page) <= 512;
        if (!narrow && sc.y1 >= 256 && std::find(tall_pages.begin(), tall_pages.end(), fr.fbp) == tall_pages.end()) {
            if (fits) {
                tall_pages.push_back(fr.fbp);  // a page the screen is drawn in: never a panel
            }
            openrac::log::info("picture: page {:x} drawn in full height ({} units wide, format {}, rows {}-{}){}",
                               fr.fbp, fr.fbw, static_cast<int>(fr.psm), sc.y0, sc.y1, fits ? "" : ": a panel's");
        }
        if (narrow || !fits || (sc.y1 < 256 && std::find(tall_pages.begin(), tall_pages.end(), fr.fbp) == tall_pages.end())) {
            ++out->stats.offscreen;
            target_now = fr.fbp + 1;
            bool listed = false;
            for (const Target& tg : out->targets) {
                listed = listed || tg.fbp == fr.fbp;
            }
            if (!listed) {
                out->targets.push_back(Target{fr.fbp, kTargetWidth, kTargetHeight});
            }
            if (std::find(offscreen_pages.begin(), offscreen_pages.end(), fr.fbp) == offscreen_pages.end()) {
                offscreen_pages.push_back(fr.fbp);
            }
        } else {
            auto sp = std::find_if(screen_pages.begin(), screen_pages.end(),
                                   [&](const ScreenPage& have) { return have.page == fr.fbp; });
            if (sp == screen_pages.end()) {
                sp = screen_pages.insert(sp, ScreenPage{fr.fbp, 0, frame_no});
            }
            const std::uint32_t high = std::min<std::uint32_t>(sc.y1 + 1, static_cast<std::uint32_t>(out->height));
            sp->last = frame_no;
            sp->pages = std::max(sp->pages, fr.fbw * ((high + rows_a_page - 1) / rows_a_page));
        }
        uscale = vscale = 1.0f;

        st.sx0 = static_cast<std::uint16_t>(sc.x0);
        st.sx1 = static_cast<std::uint16_t>(sc.x1);
        st.sy0 = static_cast<std::uint16_t>(sc.y0);
        st.sy1 = static_cast<std::uint16_t>(sc.y1);
        st.fbmsk = fr.fbmsk;

        if (prim_attr(4)) {  // TME
            const auto t0 = gs::Tex0::decode(cx.tex0);
            // Sampling an off-screen target drawn this frame: its picture.
            bool sampled_target = false;
            for (const Target& tg : out->targets) {
                if (t0.tbp0 == tg.fbp * 32 && (t0.psm == gs::kPsmct32 || t0.psm == gs::kPsmct24)) {
                    st.texture = kTargetTexture | tg.fbp;
                    uscale = static_cast<float>(1 << std::min<std::uint32_t>(t0.tw, 10)) / static_cast<float>(tg.width);
                    vscale = static_cast<float>(1 << std::min<std::uint32_t>(t0.th, 10)) / static_cast<float>(tg.height);
                    sampled_target = true;
                }
            }
            if (!sampled_target) {
                // Sampling a full-width frame buffer (the copy of the draw buffer into the display,
                // full-screen distortions): left out.
                for (const ScreenPage& sp : screen_pages) {
                    if (sp.holds(t0.tbp0)) {
                        ++out->stats.frame_copies;
                        skip = true;
                        return st;
                    }
                }
                if (!unseen) {
                    st.texture = texture_for(cx.tex0)->id;
                }
            }
            st.tcc = t0.tcc;
            st.tfx = static_cast<std::uint8_t>(t0.tfx);
            st.linear = gs::Tex1::decode(cx.tex1).mmag;
            const auto cl = gs::Clamp::decode(cx.clamp);
            st.clamp_u = static_cast<int>(cl.wms) == 1 || static_cast<int>(cl.wms) == 2;
            st.clamp_v = static_cast<int>(cl.wmt) == 1 || static_cast<int>(cl.wmt) == 2;
        }
        if (prim_attr(6)) {  // ABE
            const auto al = gs::Alpha::decode(cx.alpha);
            st.blend = true;
            st.a = al.a;
            st.b = al.b;
            st.c = al.c;
            st.d = al.d;
            st.fix = al.fix;
        }
        if (te.ate) {
            const auto atst = static_cast<std::uint8_t>(te.atst);
            const auto afail = static_cast<int>(te.afail);
            // Only a failed pixel that writes nothing (KEEP) or only depth drops its colour.
            if (atst != 1 && (afail == 0 || afail == 2)) {
                st.alpha_test = true;
                st.atst = atst;
                st.aref = te.aref;
            }
        }
        if (te.zte) {
            st.ztst = static_cast<std::uint8_t>(te.ztst);
            st.depth_test = st.ztst != 1;
            st.depth_write = !zb.zmsk;
        }
        return st;
    }

    float depth_of(std::uint32_t z) {
        const auto zb = gs::Zbuf::decode(context().zbuf);
        switch (zb.psm & 0xF) {
            case 0:
                return static_cast<float>(static_cast<double>(z) / 4294967295.0);
            case 1:
                return static_cast<float>(z & 0xFFFFFF) / 16777215.0f;
            default:
                return static_cast<float>(z & 0xFFFF) / 65535.0f;
        }
    }

    Vertex make_vertex(const Queued& qv) {
        Context& cx = context();
        const auto off = gs::Xyoffset::decode(cx.xyoffset);
        const auto t0 = gs::Tex0::decode(cx.tex0);
        Vertex v;
        v.x = (static_cast<float>(qv.x) - static_cast<float>(off.ofx)) / 16.0f;
        v.y = (static_cast<float>(qv.y) - static_cast<float>(off.ofy)) / 16.0f;
        v.z = depth_of(qv.z);
        v.rgba = qv.rgba;
        const float tw = static_cast<float>(1 << std::min<std::uint32_t>(t0.tw, 10));
        const float th = static_cast<float>(1 << std::min<std::uint32_t>(t0.th, 10));
        if (prim_attr(8)) {  // FST: texel coordinates
            v.u = static_cast<float>(qv.u) / 16.0f / tw;
            v.v = static_cast<float>(qv.v) / 16.0f / th;
            v.q = 1.0f;
        } else {
            const float qq = qv.q != 0.0f ? qv.q : 1.0f;
            v.u = qv.s / qq;
            v.v = qv.t / qq;
            v.q = qq;
        }
        v.u *= uscale;
        v.v *= vscale;
        if (!prim_attr(4)) {
            // No texture: its coordinates and Q are whatever the last textured draw left, not
            // always numbers (the menus' box interiors, which the chip then left out).
            v.u = v.v = 0.0f;
            v.q = 1.0f;
        }
        return v;
    }

    // Pictures put straight into the screen's memory: the game putting back the picture it read
    // from its frame buffer (the pause menu, each frame, page by page). The port's frame buffer
    // is the Xbox's, not the chip's memory, so what the game read back was black: the backend's
    // copy of that picture (kSnapshotTexture) is drawn over the whole screen instead, opaque, at
    // the place the uploads came.
    void screen_upload_draw() {
        const std::uint32_t p = screen_upload_page;
        screen_upload_page = ~0u;
        if (p == ~0u || out == nullptr) {
            return;
        }
        DrawState st;
        st.texture = kSnapshotTexture;
        st.tfx = 1;  // decal: the picture's colour as it is
        st.tcc = false;
        st.clamp_u = st.clamp_v = true;
        st.sx0 = 0;
        st.sy0 = 0;
        st.sx1 = static_cast<std::uint16_t>(out->width - 1);
        const int hgt = drawn_height >= 200 ? drawn_height : out->height;
        st.sy1 = static_cast<std::uint16_t>(hgt - 1);
        Vertex a{}, b{};
        a.q = 1.0f;
        a.rgba = 0x80808080u;
        b = a;
        b.x = static_cast<float>(out->width);
        b.y = static_cast<float>(hgt);
        b.u = 1.0f;
        b.v = 1.0f;
        const std::uint32_t was = target_now;
        target_now = 0;
        whole_pictures.push_back(out->vertices.size());
        emit_sprite(st, a, b);
        target_now = was;
        ++out->stats.screen_pictures;
    }

    // At the frame's end, its lines known: the pictures that cover it, as tall as it is.
    void fit_whole_pictures(Frame* out) {
        for (const std::size_t first : whole_pictures) {
            if (first + 6 > out->vertices.size()) {
                continue;
            }
            for (std::size_t i = first; i < first + 6; ++i) {
                if (out->vertices[i].y > 0.0f) {
                    out->vertices[i].y = static_cast<float>(out->height);
                }
            }
            for (Draw& d : out->draws) {
                if (d.first <= first && first < d.first + d.count) {
                    d.state.sy1 = static_cast<std::uint16_t>(out->height - 1);
                }
            }
        }
    }

    // A draw on the screen in a widescreen picture: the game's 4:3 one in the middle, narrower by as
    // much as the television widens it, but for what covers the picture from side to side or from top to
    // bottom (the fades, in strips; the black bars; the picture behind a menu).
    void emit(const DrawState& st, bool lines, const Vertex* v, int n) {
        if (!wide || target_now != 0 || wide_whole || n > 6) {
            put(st, lines, v, n);
            return;
        }
        const float w = static_cast<float>(out->width);
        float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0;
        bool straight = !lines;
        for (int i = 1; i < n; ++i) {
            x0 = std::min(x0, v[i].x);
            x1 = std::max(x1, v[i].x);
            y0 = std::min(y0, v[i].y);
            y1 = std::max(y1, v[i].y);
        }
        for (int i = 0; i < n; ++i) {
            straight = straight && (v[i].x == x0 || v[i].x == x1) && (v[i].y == y0 || v[i].y == y1);
        }
        if (straight && ((x0 <= 1.0f && x1 >= w - 1.0f) || (y0 <= 2.0f && y1 >= 400.0f))) {
            put(st, lines, v, n);
            return;
        }
        const float middle = w * 0.5f, narrower = 1.0f / OPENRAC_XBOX_WIDER;
        const float side = !wide_side ? 0.0f : x0 + x1 < w ? -static_cast<float>(OPENRAC_XBOX_WIDE_SIDE)
                                                           : static_cast<float>(OPENRAC_XBOX_WIDE_SIDE);
        Vertex moved[6];
        for (int i = 0; i < n; ++i) {
            moved[i] = v[i];
            moved[i].x = middle + (v[i].x + side - middle) * narrower;
        }
        put(wide_scissor(st), lines, moved, n);
    }

    // The scissor for a draw made narrower: the whole width stays it, unless the menus' band is on.
    DrawState wide_scissor(DrawState st) const {
        const int w = out->width;
        if (wide_band || st.sx0 > 0 || st.sx1 < w - 1) {
            const float middle = static_cast<float>(w) * 0.5f, narrower = 1.0f / OPENRAC_XBOX_WIDER;
            const float from = middle + (static_cast<float>(st.sx0) - middle) * narrower;
            const float to = middle + (static_cast<float>(st.sx1 + 1) - middle) * narrower;
            st.sx0 = static_cast<std::uint16_t>(std::max(from, 0.0f));
            st.sx1 = static_cast<std::uint16_t>(std::max(to + 0.5f, 1.0f) - 1.0f);
        }
        return st;
    }

    void put(const DrawState& st, bool lines, const Vertex* v, int n) {
        Frame& f = *out;
        if (f.draws.empty() || !(f.draws.back().state == st) || f.draws.back().lines != lines
            || f.draws.back().target != target_now || split_next) {
            split_next = false;
            Draw d;
            d.target = target_now;
            d.state = st;
            d.lines = lines;
            d.first = static_cast<std::uint32_t>(f.vertices.size());
            f.draws.push_back(d);
        }
        f.vertices.insert(f.vertices.end(), v, v + n);
        f.draws.back().count += static_cast<std::uint32_t>(n);
    }

    void draw_primitive(int type) {
        if (screen_upload_page != ~0u) {
            screen_upload_draw();
        }
        bool skip = false;
        const DrawState st = state_now(skip);
        ++out->stats.primitives;
#if !defined(OPENRAC_XBOX)
        static const char* trace = std::getenv("OPENRAC_GSVIEW_TRACE");
        if (trace != nullptr && static_cast<long>(frame_no) >= std::atol(trace) && static_cast<long>(frame_no) < std::atol(trace) + 100000) {
            const auto fr = gs::Frame::decode(context().frame);
            const auto t0 = gs::Tex0::decode(context().tex0);
            const Vertex a0 = make_vertex(queue[0]), a1 = make_vertex(queue[type == 6 ? 1 : 0]);
            std::fprintf(stderr, "prim f%u %d fbp %u fbw %u msk %08x tme %d tbp %u psm %u skip %d tgt %u rgba %08x  %.0f,%.0f - %.0f,%.0f z %.4f abe %d zte %d\n",
                         frame_no, type, fr.fbp, fr.fbw, fr.fbmsk, prim_attr(4) ? 1 : 0, t0.tbp0, t0.psm, skip ? 1 : 0, target_now,
                         queue[type == 6 ? 1 : 0].rgba, a0.x, a0.y, a1.x, a1.y, a1.z, prim_attr(6) ? 1 : 0,
                         gs::Test::decode(context().test).zte ? 1 : 0);
        }
#endif
        if (skip) {
            // A frame copy sprite: how far down the picture it takes.
            if (type == 6 && prim_attr(8)) {
                const int v = static_cast<int>(std::max(queue[0].v, queue[1].v) / 16);
                if (v > drawn_height && v <= out->height) {
                    drawn_height = v;
                }
            }
            return;
        }
        const bool gouraud = prim_attr(3);
        Vertex v[3];
        const int n = type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3;
        for (int i = 0; i < n; ++i) {
            v[i] = make_vertex(queue[i]);
        }
        // Flat shading: the last vertex's colour.
        if (!gouraud) {
            for (int i = 0; i < n; ++i) {
                v[i].rgba = v[n - 1].rgba;
            }
        }
        switch (type) {
            case 0: {  // point: a one-pixel square
                Vertex a = v[0], b = v[0];
                b.x += 1.0f;
                b.y += 1.0f;
                emit_sprite(st, a, b);
                break;
            }
            case 1:
            case 2:
                emit(st, true, v, 2);
                break;
            case 3:
            case 4:
            case 5:
                emit(st, false, v, 3);
                break;
            case 6:
                emit_sprite(st, v[0], v[1]);
                break;
            default:
                break;
        }
    }

    void emit_sprite(const DrawState& st, Vertex a, Vertex b) {
        // A sprite takes its colour, depth and Q from its second vertex.
        a.rgba = b.rgba;
        a.z = b.z;
        Vertex c = a, d = a;
        c.x = b.x;
        c.u = b.u;
        d.y = b.y;
        d.v = b.v;
        const Vertex tri[6] = {a, c, d, c, b, d};
        emit(st, false, tri, 6);
    }

    // A vertex write: XYZ2/XYZF2 (kick) or XYZ3/XYZF3 (no kick).
    void vertex(std::uint32_t x, std::uint32_t y, std::uint32_t z, bool kick) {
        const int type = static_cast<int>(prim & 7);
        const int need = type == 0 ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : type == 7 ? 99 : 3;
        Queued qv{x, y, z, rgba, s, t, q, uv_u, uv_v};
        if (queued < 3) {
            queue[queued++] = qv;
        }
        if (queued < need) {
            return;
        }
        if (kick) {
            draw_primitive(type);
        }
        // What the queue keeps for the next primitive.
        switch (type) {
            case 2:  // line strip: the last vertex starts the next line
                queue[0] = queue[1];
                queued = 1;
                break;
            case 4:  // triangle strip: the last two
                queue[0] = queue[1];
                queue[1] = queue[2];
                queued = 2;
                break;
            case 5:  // fan: the first and the last
                queue[1] = queue[2];
                queued = 2;
                break;
            default:
                queued = 0;
                break;
        }
    }

    // ---- Registers ----

    void write_register(std::uint8_t reg, u64 v) {
        switch (reg) {
            case gs::kPrim:
                prim = v & 0x7FF;
                queued = 0;
                break;
            case gs::kRgbaq:
                rgba = static_cast<std::uint32_t>(v);
                std::memcpy(&q, reinterpret_cast<const char*>(&v) + 4, 4);
                break;
            case gs::kSt: {
                const std::uint32_t lo = static_cast<std::uint32_t>(v), hi = static_cast<std::uint32_t>(v >> 32);
                std::memcpy(&s, &lo, 4);
                std::memcpy(&t, &hi, 4);
                break;
            }
            case gs::kUv:
                uv_u = gs::bits(v, 0, 14);
                uv_v = gs::bits(v, 16, 14);
                break;
            case gs::kXyzf2:
            case gs::kXyzf3:
                fog = gs::bits(v, 56, 8);
                vertex(gs::bits(v, 0, 16), gs::bits(v, 16, 16), gs::bits(v, 32, 24), reg == gs::kXyzf2);
                break;
            case gs::kXyz2:
            case gs::kXyz3:
                vertex(gs::bits(v, 0, 16), gs::bits(v, 16, 16), static_cast<std::uint32_t>(v >> 32),
                       reg == gs::kXyz2);
                break;
            case gs::kTex0_1:
            case gs::kTex0_2:
                ctx[reg - gs::kTex0_1].tex0 = v;
#if !defined(OPENRAC_XBOX)
                if (const char* tr = std::getenv("OPENRAC_GSVIEW_TRACE"); tr != nullptr && static_cast<long>(frame_no) >= std::atol(tr)) {
                    const auto t0 = gs::Tex0::decode(v);
                    std::fprintf(stderr, "tex0 f%u ctx%d tbp %u psm %u tw %u th %u cbp %u cpsm %u csa %u cld %u\n", frame_no,
                                 reg - gs::kTex0_1, t0.tbp0, t0.psm, t0.tw, t0.th, t0.cbp, t0.cpsm, t0.csa, t0.cld);
                }
#endif
                break;
            case gs::kClamp1:
            case gs::kClamp2:
                ctx[reg - gs::kClamp1].clamp = v;
                break;
            case gs::kFog:
                fog = gs::bits(v, 56, 8);
                break;
            case gs::kTex1_1:
            case gs::kTex1_2:
                ctx[reg - gs::kTex1_1].tex1 = v;
                break;
            case gs::kXyoffset1:
            case gs::kXyoffset2:
                ctx[reg - gs::kXyoffset1].xyoffset = v;
                break;
            case gs::kPrmodecont:
                prmodecont = v;
                break;
            case gs::kPrmode:
                prmode = v;
                break;
            case gs::kTexclut:
                texclut = v;
                break;
            case gs::kTexa:
                texa = v;
                break;
            case gs::kFogcol:
                fogcol = v;
                break;
            case gs::kScissor1:
            case gs::kScissor2:
                ctx[reg - gs::kScissor1].scissor = v;
                break;
            case gs::kAlpha1:
            case gs::kAlpha2:
                ctx[reg - gs::kAlpha1].alpha = v;
                break;
            case gs::kTest1:
            case gs::kTest2:
                ctx[reg - gs::kTest1].test = v;
                break;
            case gs::kFrame1:
            case gs::kFrame2:
                ctx[reg - gs::kFrame1].frame = v;
                break;
            case gs::kZbuf1:
            case gs::kZbuf2:
                ctx[reg - gs::kZbuf1].zbuf = v;
                break;
            case gs::kBitbltbuf:
                bitbltbuf = v;
                break;
            case gs::kTrxpos:
                trxpos = v;
                break;
            case gs::kTrxreg:
                trxreg = v;
                break;
            case gs::kTrxdir: {
                const std::uint32_t dir = gs::bits(v, 0, 2);
                if (dir == 0) {
                    const auto b = gs::Bitbltbuf::decode(bitbltbuf);
                    const auto p = gs::Trxpos::decode(trxpos);
                    const auto r = gs::Trxreg::decode(trxreg);
#if !defined(OPENRAC_XBOX)
                    if (std::getenv("OPENRAC_GSVIEW_TRX"))
                        std::fprintf(stderr, "trx up dbp %u dbw %u psm %u at %u,%u %ux%u\n", b.dbp, b.dbw, b.dpsm,
                                     p.dsax, p.dsay, r.rrw, r.rrh);
#endif
                    start_transfer(b.dbp, b.dbw, b.dpsm, static_cast<int>(p.dsax),
                                   static_cast<int>(p.dsay), static_cast<int>(r.rrw),
                                   static_cast<int>(r.rrh));
                } else if (dir == 2) {
#if !defined(OPENRAC_XBOX)
                    if (std::getenv("OPENRAC_GSVIEW_TRX")) {
                        const auto b = gs::Bitbltbuf::decode(bitbltbuf);
                        const auto r = gs::Trxreg::decode(trxreg);
                        std::fprintf(stderr, "trx local sbp %u -> dbp %u dbw %u %ux%u\n", b.sbp, b.dbp, b.dbw, r.rrw, r.rrh);
                    }
#endif
                    copy_local();
                }
                break;
            }
            case 0x7F:  // NOP: the port's markers
                switch (v >> 48) {
                    case OPENRAC_WIDE_BAND: wide_band = (v & 1) != 0; break;
                    case OPENRAC_WIDE_SIDE: wide_side = (v & 1) != 0; break;
                    case OPENRAC_WIDE_WHOLE: wide_whole = (v & 1) != 0; break;
                    default: break;
                }
                if ((v >> 48) == 0x574C && out->world_at < 0) {  // kWorldMarker: the world goes here
                    out->world_at = static_cast<int>(out->draws.size());
                    split_next = true;
                }
                break;
            default:
                break;  // registers that change nothing drawn here
        }
    }

    // A PACKED register descriptor's qword.
    void packed(std::uint8_t desc, const std::uint32_t* w) {
        const u64 lo = w[0] | (u64{w[1]} << 32);
        const u64 hi = w[2] | (u64{w[3]} << 32);
        switch (desc) {
            case 0x0:
                write_register(gs::kPrim, lo & 0x7FF);
                break;
            case 0x1:  // RGBAQ: one byte per word; Q from the last ST
                rgba = (w[0] & 0xFF) | ((w[1] & 0xFF) << 8) | ((w[2] & 0xFF) << 16) | ((w[3] & 0xFF) << 24);
                q = pending_q;
                break;
            case 0x2:  // ST, and Q for the next RGBAQ
                std::memcpy(&s, &w[0], 4);
                std::memcpy(&t, &w[1], 4);
                std::memcpy(&pending_q, &w[2], 4);
                break;
            case 0x3:
                uv_u = w[0] & 0x3FFF;
                uv_v = w[1] & 0x3FFF;
                break;
            case 0x4:  // XYZF2: Z 24 bits at bit 4 of the third word, F at bit 4 of the fourth
            case 0xC: {
                const bool adc = ((hi >> 47) & 1) != 0;
                fog = (w[3] >> 4) & 0xFF;
                vertex(w[0] & 0xFFFF, w[1] & 0xFFFF, (w[2] >> 4) & 0xFFFFFF, desc == 0x4 && !adc);
                break;
            }
            case 0x5:
            case 0xD: {
                const bool adc = ((hi >> 47) & 1) != 0;
                vertex(w[0] & 0xFFFF, w[1] & 0xFFFF, w[2], desc == 0x5 && !adc);
                break;
            }
            case 0xA:
                fog = (w[3] >> 4) & 0xFF;
                break;
            case 0xE:
                write_register(static_cast<std::uint8_t>(hi & 0xFF), lo);
                break;
            case 0xF:
                break;
            default:  // TEX0, CLAMP: their register's value as it is
                write_register(desc == 0x6 ? gs::kTex0_1 : desc == 0x7 ? gs::kTex0_2
                               : desc == 0x8 ? gs::kClamp1 : gs::kClamp2,
                               lo);
                break;
        }
    }

    // A frame's GIF data (all its DIRECTs, in order): tags and their data.
    struct Gif {
        int mode = -1;             // the current tag's format, -1 between tags
        std::uint32_t loops = 0, nreg = 0, reg = 0;
        u64 regs = 0;
        u64 reglist_pending = 0;  // REGLIST's second register of a qword
    } gif;

    void gif_qword(const std::uint32_t* w) {
        ++out->stats.gif_qwords;
        if (gif.mode < 0 || gif.loops == 0) {
            // A tag.
            const u64 lo = w[0] | (u64{w[1]} << 32);
            const u64 hi = w[2] | (u64{w[3]} << 32);
            gif.loops = static_cast<std::uint32_t>(lo & 0x7FFF);
            const bool pre = ((lo >> 46) & 1) != 0;
            const std::uint32_t pr = static_cast<std::uint32_t>((lo >> 47) & 0x7FF);
            gif.mode = static_cast<int>((lo >> 58) & 3);
            gif.nreg = static_cast<std::uint32_t>((lo >> 60) & 0xF);
            if (gif.nreg == 0) {
                gif.nreg = 16;
            }
            gif.regs = hi;
            gif.reg = 0;
            if (pre && gif.mode == 0) {
                write_register(gs::kPrim, pr);
            }
            if (gif.mode == 2 || gif.mode == 3) {
                ++out->stats.uploads;
            }
            if (gif.loops == 0) {
                gif.mode = -1;
            }
            return;
        }
        switch (gif.mode) {
            case 0: {  // PACKED: one register a qword
                packed(static_cast<std::uint8_t>((gif.regs >> (4 * gif.reg)) & 0xF), w);
                if (++gif.reg == gif.nreg) {
                    gif.reg = 0;
                    if (--gif.loops == 0) {
                        gif.mode = -1;
                    }
                }
                break;
            }
            case 1: {  // REGLIST: two registers a qword, values as the registers hold them
                for (int half = 0; half < 2 && gif.loops > 0; ++half) {
                    const u64 v = w[half * 2] | (u64{w[half * 2 + 1]} << 32);
                    const auto d = static_cast<std::uint8_t>((gif.regs >> (4 * gif.reg)) & 0xF);
                    if (d != 0xE && d != 0xF) {
                        write_register(d == 0x6 ? gs::kTex0_1 : d == 0x7 ? gs::kTex0_2
                                       : d == 0x8 ? gs::kClamp1 : d == 0x9 ? gs::kClamp2 : d, v);
                    }
                    if (++gif.reg == gif.nreg) {
                        gif.reg = 0;
                        --gif.loops;
                    }
                }
                if (gif.loops == 0) {
                    gif.mode = -1;  // an odd count's last half qword is padding
                }
                break;
            }
            default: {  // IMAGE
                write_pixels(reinterpret_cast<const std::uint8_t*>(w), 16);
                if (--gif.loops == 0) {
                    gif.mode = -1;
                }
                break;
            }
        }
    }

    // ---- The DMA chain and VIF codes ----

    // Words of the VIF stream with their addresses (DIRECT data starts at a qword boundary of
    // memory; a DMA tag adds its upper two words to the stream).
    // A block of the game's data (a picture, 16 qwords or more) has its place here and nothing in it:
    // `held` says where it is, and what is not a picture's pixels is copied in when it is reached
    // (bring). The pause menu sends its background each frame: copying it was 1.1 MB a tick.
    struct Words {
        std::unique_ptr<std::uint32_t[]> at;
        std::size_t count = 0, room = 0;
        std::size_t size() const { return count; }
        std::uint32_t& operator[](std::size_t i) { return at[i]; }
        void push_back(std::uint32_t v) { *more(1) = v; }
        // `n` more words, as they come (not zeroed).
        std::uint32_t* more(std::size_t n) {
            if (count + n > room) {
                const std::size_t bigger = std::max<std::size_t>({count + n, room * 2, 8192});
                std::unique_ptr<std::uint32_t[]> grown(new std::uint32_t[bigger]);
                if (count != 0) {
                    std::memcpy(grown.get(), at.get(), count * 4);
                }
                at = std::move(grown);
                room = bigger;
            }
            std::uint32_t* p = at.get() + count;
            count += n;
            return p;
        }
    };
    Words words;
    struct Held {
        std::size_t first, count;
        const std::uint32_t* from;
    };
    std::vector<Held> held;
    std::size_t next_held = 0;

    // Whether the words before `end` are all there; run_vif reads none before this. `i`: where it is.
    void bring(std::size_t i, std::size_t end) {
        while (next_held < held.size() && held[next_held].first < end) {
            const Held& h = held[next_held];
            if (h.first + h.count > i) {
                std::memcpy(&words[h.first], h.from, h.count * 4);
            }
            ++next_held;
        }
    }
    // Words `i` to `end`, read where they are: in the game's memory while one block of it has them all
    // (its lists were copied here first until boot143, 200 KB a picture on Batalia).
    const std::uint32_t* look(std::size_t i, std::size_t end) {
        while (next_held < held.size() && held[next_held].first + held[next_held].count <= i) {
            ++next_held;
        }
        if (next_held < held.size()) {
            const Held& h = held[next_held];
            if (h.first <= i && end <= h.first + h.count) {
                return h.from + (i - h.first);
            }
            bring(i, end);
        }
        return &words[i];
    }
    // Where each run of words read from one place starts: its first word and its address (the
    // VIF codes that align to a qword ask for a word's address; a word's own list of them was a
    // second copy of the whole stream, 2 MB a frame in the pause menu).
    struct Run {
        std::size_t first;
        std::uint32_t at;
    };
    std::vector<Run> runs;
    std::vector<Mark> marks;

    // Marks in the `bytes` read from `at` on: the word each comes before.
    void see_marks(std::uint32_t at, std::uint32_t bytes, std::uint32_t back = 0) {
        for (Mark& m : marks) {
            if (m.word == ~0u && m.at >= at && m.at < at + bytes) {
                m.word = static_cast<std::uint32_t>(words.size()) - back + (back ? 0 : (m.at - at) / 4);
            }
        }
    }

    // A moby of the game's own list, in the target being drawn, scissored as its context is.
    void draw_mark(const Mark& mk) {
        if (screen_upload_page != ~0u) {
            screen_upload_draw();
        }
        const u64 was = prim;
        prim = 0;  // context 1, untextured
        bool skip = false;
        DrawState st = state_now(skip);
        prim = was;
        Draw d;
        d.target = target_now;
        d.state = st;
        d.own = mk.id;
        d.first = static_cast<std::uint32_t>(out->vertices.size());
        out->draws.push_back(d);
        split_next = true;
    }

    void run_at(std::uint32_t at) {
        if (runs.empty() || at != runs.back().at + 4 * static_cast<std::uint32_t>(words.size() - runs.back().first)) {
            runs.push_back(Run{words.size(), at});
        }
    }

    // The address word `i` was read from.
    std::uint32_t address_of(std::size_t i) const {
        auto it = std::upper_bound(runs.begin(), runs.end(), i, [](std::size_t x, const Run& r) { return x < r.first; });
        if (it == runs.begin()) {
            return 0;
        }
        --it;
        return it->at + 4 * static_cast<std::uint32_t>(i - it->first);
    }

    void walk_chain(const std::uint8_t* ram, std::uint32_t size, std::uint32_t tag) {
        // A frame that sends a level's textures or a movie's picture takes a megabyte or two here;
        // the usual one a tenth: the room goes back.
        if (words.room > (128u << 10) && words.size() < words.room / 4) {
            words = Words{};
        }
        words.count = 0;
        held.clear();
        next_held = 0;
        runs.clear();
        const std::uint32_t mask = size - 1;  // a power of two
        auto ra = [&](std::uint32_t a) { return a & mask & ~0xFu; };
        auto data = [&](std::uint32_t at, std::uint32_t q) {
            at = ra(at);
            // Not wrapping past the end of memory: the words in one copy.
            if (at + q * 16 <= size) {
                const std::size_t n = std::size_t{q} * 4;
                const auto* from = reinterpret_cast<const std::uint32_t*>(ram + at);
                run_at(at);
                if (q >= 16) {
                    held.push_back(Held{words.size(), n, from});
                    (void)words.more(n);
                } else {
                    std::memcpy(words.more(n), from, n * 4);
                }
                return;
            }
            for (std::uint32_t k = 0; k < q * 4; ++k) {
                const std::uint32_t a = (at + 4 * k) & mask;
                std::uint32_t v;
                std::memcpy(&v, ram + a, 4);
                run_at(a);
                words.push_back(v);
            }
        };
        std::uint32_t addr = ra(tag);
        std::vector<std::uint32_t> stack;
        for (int n = 0; n < 100000; ++n) {
            std::uint32_t lo, hi;
            std::memcpy(&lo, ram + addr, 4);
            std::memcpy(&hi, ram + addr + 4, 4);
            const std::uint32_t qwc = lo & 0xFFFF;
            const std::uint32_t id = (lo >> 28) & 7;
            const std::uint32_t a = hi & 0x7FFFFFFF;
            if ((hi >> 31) != 0) {  // scratchpad data: not in main RAM
                out->stats.chain_broken = true;
                return;
            }
            out->stats.chain_words = static_cast<std::uint32_t>(words.size());
            for (std::uint32_t k = 2; k < 4; ++k) {
                std::uint32_t v;
                std::memcpy(&v, ram + addr + 4 * k, 4);
                run_at(addr + 4 * k);
                words.push_back(v);
            }
            const std::uint32_t next = (addr + 16) & mask;
            if (!marks.empty()) {
                // Before the tag's own two words (they are in): the DIRECT there may be what turns
                // the drawing from a small picture back to the screen.
                see_marks(addr, 16, 2);
                if (id != 0 && id != 3 && id != 4) {
                    see_marks(next, qwc * 16);
                }
            }
            switch (id) {
                case 0:  // refe
                    data(a, qwc);
                    return;
                case 1:  // cnt
                    data(next, qwc);
                    addr = ra(next + qwc * 16);
                    break;
                case 2:  // next
                    data(next, qwc);
                    addr = ra(a);
                    break;
                case 3:  // ref
                case 4:  // refs
                    data(a, qwc);
                    addr = next;
                    break;
                case 5:  // call
                    data(next, qwc);
                    if (stack.size() >= 2) {
                        out->stats.chain_broken = true;
                        return;
                    }
                    stack.push_back(ra(next + qwc * 16));
                    addr = ra(a);
                    break;
                case 6:  // ret
                    data(next, qwc);
                    if (stack.empty()) {
                        return;
                    }
                    addr = stack.back();
                    stack.pop_back();
                    break;
                default:  // end
                    data(next, qwc);
                    return;
            }
        }
        out->stats.chain_broken = true;
    }

    // The strip being unpacked for VU1: its GIF tag at address 0, then ST (V2-32) at 1, colours
    // (V4-8) at 2, positions (V3-32) at 3, drawn by the next MSCAL. Read as the desktop port's
    // ListDecoder does (game/common/frontend/frame.cpp, note_strip_unpack and unpacked_strip).
    struct {
        bool tag = false;
        std::uint32_t prim = 0, count = 0;
        const std::uint32_t *st = nullptr, *rgba = nullptr, *xyz = nullptr;
    } strip;

    void strip_unpack(std::uint32_t at, std::uint32_t vn, std::uint32_t vl, std::uint32_t count, const std::uint32_t* w) {
        if (at == 0 && vn == 3 && vl == 0 && count == 1) {
            // The colours and positions of the strip just drawn are still in VU1's memory: water's
            // second layer sends its ST alone.
            const std::uint32_t was = strip.count;
            strip.count = w[0] & 0x7FFF;
            strip.st = nullptr;
            if (strip.count != was) {
                strip.rgba = strip.xyz = nullptr;
            }
            const std::uint32_t pre = (w[1] >> 14) & 1;
            strip.prim = pre != 0 ? (w[1] >> 15) & 0x7FF : static_cast<std::uint32_t>(prim);
            strip.tag = pre != 0 && (strip.prim & 7) == 4 && strip.count >= 3;
        } else if (strip.tag && count == strip.count) {
            if (at == 1 && vn == 1 && vl == 0) {
                strip.st = w;
            } else if (at == 2 && vn == 3 && vl == 2) {
                strip.rgba = w;
            } else if (at == 3 && vn == 2 && vl == 0) {
                strip.xyz = w;
            }
        }
    }

    // The state the GS has for a strip with this PRIM; false: not one of the world's.
    bool strip_state(Strip& s, std::uint32_t with) {
        const u64 prim_was = prim;
        const std::uint32_t target_was = target_now;
        prim = with;
        bool skip = false;
        s.state = state_now(skip);
        const auto te = gs::Test::decode(context().test);
        const auto zb = gs::Zbuf::decode(context().zbuf);
        const auto al = gs::Alpha::decode(context().alpha);
        const bool screen = target_now == 0;
        s.fogged = prim_attr(5);
        prim = prim_was;
        target_now = target_was;
        if (skip || !screen || (s.state.texture & kTargetTexture) != 0) {
            return false;
        }
        // Its depth: not written where the alpha test always fails and then keeps the colour alone
        // (the pools), written by a sea (blended by a FIX past three quarters: effects.cpp's
        // liquid_strip) or an unblended strip.
        const bool colour_only = te.ate && static_cast<int>(te.atst) == 0
                                 && (static_cast<int>(te.afail) == 1 || static_cast<int>(te.afail) == 3);
        const bool sea = al.a == 0 && al.b == 1 && al.c == 2 && al.d == 1 && al.fix > 0x60;
        s.state.depth_write = !colour_only && !zb.zmsk && (sea || !s.state.blend);
        return true;
    }

#if defined(OPENRAC_XBOX)
    // A kept sheet, drawn by the next program start: its corners are not in the list.
    void sheet_draw(std::uint32_t use) {
        const openrac_xbox_sheet_use u = openrac_xbox_sheet_uses[use % OPENRAC_XBOX_SHEET_USES];
        const openrac_xbox_sheet& sheet = openrac_xbox_sheets[u.sheet % OPENRAC_XBOX_SHEETS];
        if (sheet.v == nullptr) {
            return;
        }
        // What a second layer that sends its texture's places alone finds in VU1's memory.
        strip = {};
        strip.count = sheet.count;
        strip.rgba = reinterpret_cast<const std::uint32_t*>(G(sheet.rgba));
        strip.xyz = reinterpret_cast<const std::uint32_t*>(G(sheet.xyz));
        Strip s;
        if (unseen || out->strips.size() >= kStrips || !strip_state(s, u.prim)) {
            return;
        }
        s.sheet = u.sheet + 1;
        s.count = sheet.count;
        s.du = u.du;
        s.dv = u.dv;
        std::memcpy(s.sphere, sheet.sphere, sizeof s.sphere);
        out->strips.push_back(s);
    }
#endif

    void strip_draw() {
        const bool whole = strip.tag && strip.st != nullptr && strip.rgba != nullptr && strip.xyz != nullptr;
        strip.tag = false;
        Strip s;
        if (!whole || unseen || out->strip_vertices.count + strip.count > kStripVertices || out->strips.size() >= kStrips
            || !strip_state(s, strip.prim)) {
            return;
        }
        s.first = out->strip_vertices.count;
        s.count = strip.count;
        StripVertex* v = out->strip_vertices.more(s.count + (s.count & 1));  // the next one's start stays even
        if (v == nullptr) {
            return;
        }
        float low[3] = {1.0e30f, 1.0e30f, 1.0e30f}, high[3] = {-1.0e30f, -1.0e30f, -1.0e30f};
        const auto one = [&](std::uint32_t k) {
            float at[3];
            std::memcpy(at, strip.xyz + k * 3, 12);
            const std::uint32_t c = strip.rgba[k];
            v[k].x = at[0];
            v[k].y = at[1];
            v[k].z = at[2];
            v[k].argb = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            std::memcpy(&v[k].s, strip.st + k * 2, 8);
            for (int i = 0; i < 3; ++i) {
                low[i] = at[i] < low[i] ? at[i] : low[i];
                high[i] = at[i] > high[i] ? at[i] : high[i];
            }
        };
        std::uint32_t k = 0;
#if defined(OPENRAC_XBOX)
        // Batalia has four thousand of these a frame, and each waited for the memory: two at a time, what
        // is read asked for ahead, what is written sent straight there (the other thread reads it).
        static_assert(sizeof(StripVertex) == 24);
        if ((reinterpret_cast<std::uintptr_t>(v) & 15) == 8 && s.count != 0) {
            one(k++);
        }
        if ((reinterpret_cast<std::uintptr_t>(v + k) & 15) == 0) {
            __m128 least = _mm_set1_ps(1.0e30f), most = _mm_set1_ps(-1.0e30f);
            for (; k + 2 <= s.count; k += 2) {
                const float* p = reinterpret_cast<const float*>(strip.xyz + k * 3);
                const float* t = reinterpret_cast<const float*>(strip.st + k * 2);
                _mm_prefetch(reinterpret_cast<const char*>(p) + 128, _MM_HINT_NTA);
                _mm_prefetch(reinterpret_cast<const char*>(t) + 96, _MM_HINT_NTA);
                _mm_prefetch(reinterpret_cast<const char*>(strip.rgba + k) + 64, _MM_HINT_NTA);
                std::uint32_t c[2];
                for (int i = 0; i < 2; ++i) {
                    const std::uint32_t w = strip.rgba[k + i];
                    c[i] = (w & 0xFF00FF00u) | ((w & 0xFFu) << 16) | ((w >> 16) & 0xFFu);
                }
                const __m128 a = _mm_loadu_ps(p);                                                  // x0 y0 z0 x1
                const __m128 b = _mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(p + 4));  // y1 z1
                const __m128 st = _mm_loadu_ps(t);                                                 // s0 t0 s1 t1
                const __m128 c0 = _mm_load_ss(reinterpret_cast<const float*>(&c[0]));
                const __m128 c1 = _mm_load_ss(reinterpret_cast<const float*>(&c[1]));
                const __m128 zc = _mm_shuffle_ps(a, c0, _MM_SHUFFLE(0, 0, 2, 2));
                const __m128 xy = _mm_shuffle_ps(a, b, _MM_SHUFFLE(0, 0, 3, 3));                   // x1 x1 y1 y1
                const __m128 zd = _mm_shuffle_ps(b, c1, _MM_SHUFFLE(0, 0, 1, 1));
                float* o = reinterpret_cast<float*>(v + k);
                _mm_stream_ps(o, _mm_shuffle_ps(a, zc, _MM_SHUFFLE(2, 0, 1, 0)));
                _mm_stream_ps(o + 4, _mm_shuffle_ps(st, xy, _MM_SHUFFLE(2, 0, 1, 0)));
                _mm_stream_ps(o + 8, _mm_shuffle_ps(zd, st, _MM_SHUFFLE(3, 2, 2, 0)));
                const __m128 second = _mm_shuffle_ps(xy, b, _MM_SHUFFLE(1, 1, 2, 0));
                least = _mm_min_ps(least, _mm_min_ps(a, second));
                most = _mm_max_ps(most, _mm_max_ps(a, second));
            }
            _mm_sfence();
            float l[4], m[4];
            _mm_storeu_ps(l, least);
            _mm_storeu_ps(m, most);
            for (int i = 0; i < 3; ++i) {
                low[i] = std::min(low[i], l[i]);
                high[i] = std::max(high[i], m[i]);
            }
        }
#endif
        for (; k < s.count; ++k) {
            one(k);
        }
        float far2 = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const float half = (high[i] - low[i]) * 0.5f;
            s.sphere[i] = low[i] + half;
            far2 += half * half;
        }
        s.sphere[3] = std::sqrt(far2);
        out->strips.push_back(s);
    }

    void run_vif() {
        strip = {};
        std::size_t i = 0;
        std::uint32_t cl = 1, wl = 1;
        const std::size_t n = words.size();
        std::vector<Mark> seen;
        for (const Mark& m : marks) {
            if (m.word != ~0u) {
                seen.push_back(m);
            }
        }
        std::stable_sort(seen.begin(), seen.end(), [](const Mark& a, const Mark& b) { return a.word < b.word; });
        std::size_t next_mark = 0;
        std::uint32_t sheet = ~0u;  // the kept sheet the next program start draws
        while (i < n) {
            while (next_mark < seen.size() && i >= seen[next_mark].word && gif.mode < 0) {
                draw_mark(seen[next_mark++]);
            }
            const std::uint32_t w = *look(i, i + 1);
            ++i;
            const std::uint32_t cmd = (w >> 24) & 0x7F;
            const std::uint32_t num = (w >> 16) & 0xFF;
            const std::uint32_t imm = w & 0xFFFF;
            if (cmd >= 0x60) {  // UNPACK: data for VU1, sized by the write cycle
                const std::uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
                const std::uint32_t count = num == 0 ? 256 : num;
                const std::uint32_t read = wl <= cl ? count : cl * (count / wl) + std::min(count % wl, cl);
                const std::uint32_t bits = (32u >> vl) * (vn + 1) * read;
                if ((imm & 0x3FF) <= 3 && i + (bits + 31) / 32 <= n) {
                    strip_unpack(imm & 0x3FF, vn, vl, count, look(i, i + (bits + 31) / 32));
                }
                i += (bits + 31) / 32;
                continue;
            }
            switch (cmd) {
                case 0x01:
                    cl = imm & 0xFF;
                    wl = (imm >> 8) & 0xFF;
                    break;
                case 0x14:
                case 0x15:
                case 0x17:
                    if (out->first_vu < 0) {
                        out->first_vu = static_cast<int>(out->draws.size());
                        split_next = true;
                    }
#if defined(OPENRAC_XBOX)
                    if (sheet != ~0u) {
                        sheet_draw(sheet);
                        sheet = ~0u;
                    } else
#endif
                    if (strip.tag) {
                        strip_draw();
                    } else {
                        strip = {};
                    }
                    ++out->stats.vu_calls;
                    break;
#if defined(OPENRAC_XBOX)
                case 0x07:
                    if ((w & 0xFFFF0000u) == OPENRAC_XBOX_SHEET_MARK) {
                        sheet = imm;
                    }
                    break;
#endif
                case 0x20:
                    i += 1;
                    break;
                case 0x30:
                case 0x31:
                    i += 4;
                    break;
                case 0x4A:
                    while (i < n && (address_of(i) & 7) != 0) {
                        ++i;
                    }
                    i += static_cast<std::size_t>(num == 0 ? 256 : num) * 2;
                    break;
                case 0x50:
                case 0x51: {
                    std::uint32_t qw = imm == 0 ? 65536 : imm;
                    while (i < n && (address_of(i) & 15) != 0) {
                        ++i;
                    }
                    while (qw > 0 && i + 4 <= n) {
                        // Image data: a run of its qwords in one piece.
                        if ((gif.mode == 2 || gif.mode == 3) && gif.loops > 1) {
                            std::uint32_t k = std::min<std::uint32_t>(gif.loops, qw);
                            k = std::min<std::uint32_t>(k, static_cast<std::uint32_t>((n - i) / 4));
                            // Straight from the game's memory where that is all of it.
                            while (next_held < held.size() && held[next_held].first + held[next_held].count <= i) {
                                ++next_held;
                            }
                            const std::uint32_t* from = &words[i];
                            if (next_held < held.size()) {
                                const Held& h = held[next_held];
                                if (h.first <= i && (h.first + h.count - i) / 4 > 0) {
                                    from = h.from + (i - h.first);
                                    k = std::min<std::uint32_t>(k, static_cast<std::uint32_t>((h.first + h.count - i) / 4));
                                } else if (h.first > i && (h.first - i) / 4 > 0) {
                                    k = std::min<std::uint32_t>(k, static_cast<std::uint32_t>((h.first - i) / 4));
                                } else {
                                    bring(i, i + std::size_t{k} * 4);
                                }
                            }
                            write_pixels(reinterpret_cast<const std::uint8_t*>(from), std::size_t{k} * 16);
                            out->stats.gif_qwords += k;
                            gif.loops -= k;
                            if (gif.loops == 0) {
                                gif.mode = -1;
                            }
                            qw -= k;
                            i += std::size_t{k} * 4;
                            continue;
                        }
                        gif_qword(look(i, i + 4));
                        i += 4;
                        --qw;
                    }
                    break;
                }
                default:
                    break;  // NOP, OFFSET, BASE, ITOP, STMOD, MSKPATH3, MARK, flushes
            }
        }
        while (next_mark < seen.size()) {
            draw_mark(seen[next_mark++]);
        }
    }
};

Translator::Translator() : m(std::make_unique<Impl>()) {}

std::vector<Mark>& Translator::marks() {
    return m->marks;
}

Translator::~Translator() = default;

void Translator::upload(std::uint32_t bp, std::uint32_t bw, std::uint8_t psm, int x, int y, int w,
                        int h, const std::uint8_t* pixels) {
    if (w <= 0 || h <= 0) {
        return;
    }
    m->settle();
    Transfer saved = m->trx;
    m->start_transfer(bp, bw, psm, x, y, w, h);
    const int bits = pixel_bits(psm);
    m->write_pixels(pixels, (static_cast<std::size_t>(w) * h * bits + 7) / 8);
    m->trx = saved;
}

void Translator::picture(std::uint32_t bp, int w, int h, const std::uint8_t* rgba) {
    Impl::Picture p;
    p.w = w;
    p.h = h;
    p.rgba.resize(static_cast<std::size_t>(w) * h);
    std::memcpy(p.rgba.data(), rgba, p.rgba.size() * 4);
    p.version = ++m->picture_version;
    m->pictures[bp] = std::move(p);
}

void Translator::forget(std::uint32_t bp) {
    m->pictures.erase(bp);
    ++m->picture_version;
}

void Translator::frame(const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t tag, Frame& out, bool unseen) {
    if (!unseen) {
        m->settle();
    }
    m->unseen = unseen;
    out.vertices.clear();
    out.draws.clear();
    out.targets.clear();
    out.world_at = -1;
    out.first_vu = -1;
    out.strips.clear();
    out.strip_vertices.count = 0;
    out.stats = FrameStats{};
    ++m->frame_no;
    m->forget_screens();
    static std::uint32_t seen_frames = 0;
    if (!unseen && (++seen_frames & 63) == 0) {
        m->evict();
        m->forget_uploads();
    }
    m->out = &out;
    m->gif = Impl::Gif{};
    m->split_next = false;
#if defined(OPENRAC_XBOX)
    m->wide = openrac_xbox_wide != 0;
#endif
    m->wide_band = m->wide_side = m->wide_whole = false;
    m->queued = 0;
    m->screen_upload_page = ~0u;
    m->whole_pictures.clear();
    m->drawn_height = 0;
    out.height = 448;  // the display's; the lines drawn in, when the frame shows them, below
    m->walk_chain(ram, ram_size, tag);
    m->run_vif();
    m->screen_upload_draw();
    // The picture is drawn in fewer lines than the display shows (stretched by the copy left
    // out): the frame's height is those lines, so the backend stretches them over the screen as
    // the copy did (the menus' and the HUD's bottom 32 lines were cut off, the pause shadow short).
    // A frame without that copy, soon after one with it, says how many lines that had: the world's are the
    // same (the last step of the fade when the ship takes off: 32 lines at the bottom stayed bright). Whether
    // it has the world is the caller's to know: some have no marker for it.
    out.usual_height = 0;
    if (m->drawn_height != 0) {
        m->last_height = m->drawn_height;
        m->last_height_frame = m->frame_no;
    } else if (m->frame_no - m->last_height_frame <= 12) {
        out.usual_height = m->last_height;
    }
    if (m->drawn_height >= 200 && m->drawn_height < out.height) {
        out.height = m->drawn_height;
    }
    m->fit_whole_pictures(&out);
    m->out = nullptr;
    m->unseen = false;
}

void Translator::set_height(Frame& f, int lines) {
    f.height = lines;
    m->fit_whole_pictures(&f);
}

void Translator::handed_over() {
    m->handed[0] = m->handed[1];
    m->handed[1] = m->frame_no;
}

const Texture* Translator::texture(std::uint32_t id) const {
    auto it = m->store.find(id);
    return it == m->store.end() ? nullptr : &it->second.tex;
}

void Translator::forget_texels(std::uint32_t id) {
    auto it = m->store.find(id);
    if (it != m->store.end()) {
        std::vector<std::uint32_t>().swap(it->second.tex.rgba);
    }
}

std::uint32_t Translator::texture_at(std::uint64_t tex0) {
    m->settle();
    const auto* c = m->texture_for(tex0);
    return c != nullptr ? c->id : 0;
}

std::string Translator::texture_key(std::uint32_t id) const {
    auto it = m->store.find(id);
    return it == m->store.end() ? std::string() : it->second.key;
}

std::size_t Translator::texture_count() const {
    return m->store.size();
}

std::vector<std::uint32_t> Translator::take_evicted() {
    std::vector<std::uint32_t> out;
    out.swap(m->evicted);
    return out;
}

}  // namespace openrac::gsview
