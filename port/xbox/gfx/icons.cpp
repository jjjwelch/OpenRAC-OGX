// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// gfx/icons.h.

#include "xbox/gfx/icons.h"

#include <algorithm>
#include <cstddef>

namespace openrac::gsview {
namespace {

#include "xbox/gfx/icons_data.inc"

// The fonts' size, and the row of button cells in them: Cross, Square, Triangle, Circle, L1, L2,
// R1, R2, each 24 x 16.
constexpr int kFontWidth = 256, kFontHeight = 128;
constexpr int kCellRow = 96, kCellWidth = 24, kCellHeight = 16, kCells = 8;
constexpr int kIconSize = 64;

// The hashes (below) of the game's own pictures: the three fonts' rows of cells, the memory card.
constexpr std::uint32_t kFontRows[] = {0x5191441Cu, 0x2B3EF056u, 0xF042C39Cu};
constexpr std::uint32_t kCard = 0xFF3A1643u;

std::uint32_t hash(const std::uint32_t* texels, int stride, int w, int h) {
    std::uint32_t v = 2166136261u;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            v = (v ^ texels[y * stride + x]) * 16777619u;
        }
    }
    return v;
}

// The Controls page: a picture 512 x 256 in two textures side by side, one a language, with the
// controller drawn in it and the shoulder buttons' names in its labels.
constexpr int kHalf = 256;
constexpr int kPadWidth = 224, kPadHeight = 132;
constexpr int kNameWidth = 21, kNameHeight = 13;
constexpr std::uint32_t kGround = 0xFF100808u;
// The button cells are written darker, for the text's colour; here they are drawn as they are.
constexpr float kCellLight = 1.45f;

struct ControlsPage {
    std::uint32_t left, right;       // The hashes of the two halves.
    int pad_x, pad_y;                // Where the controller's picture goes.
    int l1_x, l1_y, r1_x, r1_y;      // The names' corners; L2 and R2 are kNextName further on.
};
constexpr int kNextName = 32;
constexpr ControlsPage kPages[] = {
    {0x55376D3Eu, 0xEF57465Cu, 108, 66, 58, 45, 401, 46},  // English
    {0xFD93B6ACu, 0xE9744204u, 95, 67, 41, 43, 413, 43},   // French
    {0x91C16496u, 0x162B7562u, 95, 66, 49, 42, 403, 40},   // German
    {0xE057D939u, 0x1AFC5CC0u, 96, 66, 33, 45, 416, 46},   // Spanish
    {0xF833A6FBu, 0xEEAB75A2u, 108, 66, 76, 42, 401, 46},  // Japanese
};

// The menus' previews drawn over: 256 x 256 textures with the picture in the corner.
struct Preview {
    std::uint32_t hash;
    const std::uint32_t* colours;
    const std::uint8_t* picture;
    int width, height;
};
constexpr Preview kPreviews[] = {
    {0x922E5A3Au, kControlsPreviewColours, kControlsPreview, 147, 133},
    {0x23980229u, kSavePreviewColours, kSavePreview, 146, 133},
    {0x2EBA1EE7u, kLoadPreviewColours, kLoadPreview, 146, 133},
};

// One half of the page (its left edge at `from` of the whole).
struct Half {
    std::uint32_t* texels;
    int from;

    std::uint32_t* at(int x, int y) const {
        x -= from;
        return x >= 0 && x < kHalf && y >= 0 && y < kHalf ? texels + y * kHalf + x : nullptr;
    }
};

// Puts a picture at (x, y): colour 0 leaves the texel.
void put(const Half& half, const std::uint32_t* colours, const std::uint8_t* picture, int w, int h, int x, int y) {
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
            const std::uint8_t v = picture[j * w + i];
            std::uint32_t* t = half.at(x + i, y + j);
            if (v != 0 && t != nullptr) {
                *t = colours[v];
            }
        }
    }
}

// Clears a shoulder button's name at (x, y) and draws button cell `cell` in its middle.
void put_name(const Half& half, int cell, int x, int y) {
    for (int j = 0; j < kNameHeight; ++j) {
        for (int i = 0; i < kNameWidth; ++i) {
            if (std::uint32_t* t = half.at(x + i, y + j)) {
                *t = kGround;
            }
        }
    }
    for (int j = 0; j < kCellHeight; ++j) {
        for (int i = 0; i < kCellWidth; ++i) {
            const std::uint32_t from = kButtonCells[(cell * kCellHeight + j) * kCellWidth + i];
            const std::uint32_t a = from >> 24;
            std::uint32_t* t = half.at(x - 3 + i, y - 1 + j);
            if (a == 0 || t == nullptr) {
                continue;
            }
            std::uint32_t mixed = 0xFF000000u;
            for (int shift = 0; shift < 24; shift += 8) {
                const auto lit = std::min<std::uint32_t>(
                    static_cast<std::uint32_t>(static_cast<float>(from >> shift & 0xFF) * kCellLight), 255);
                mixed |= (lit * a + (*t >> shift & 0xFF) * (255 - a)) / 255 << shift;
            }
            *t = mixed;
        }
    }
}

// The Controls page's halves and the menus' previews.
void put_pictures(std::vector<std::uint32_t>& texels) {
    const std::uint32_t v = hash(texels.data(), kHalf, kHalf, kHalf);
    for (const Preview& p : kPreviews) {
        if (v == p.hash) {
            put({texels.data(), 0}, p.colours, p.picture, p.width, p.height, 0, 0);
            return;
        }
    }
    for (const ControlsPage& page : kPages) {
        if (v == page.left || v == page.right) {
            const Half half{texels.data(), v == page.left ? 0 : kHalf};
            put(half, kControllerColours, kController, kPadWidth, kPadHeight, page.pad_x, page.pad_y);
            // The cells of L1 and R1 are 4 and 6, of L2 and R2 5 and 7.
            put_name(half, 4, page.l1_x, page.l1_y);
            put_name(half, 5, page.l1_x + kNextName, page.l1_y);
            put_name(half, 6, page.r1_x, page.r1_y);
            put_name(half, 7, page.r1_x + kNextName, page.r1_y);
            return;
        }
    }
}

}  // namespace

void put_icons(std::vector<std::uint32_t>& texels, int w, int h) {
    if (w == kFontWidth && h == kFontHeight) {
        std::uint32_t* row = texels.data() + kCellRow * kFontWidth;
        const std::uint32_t v = hash(row, kFontWidth, kCells * kCellWidth, kCellHeight);
        for (const std::uint32_t known : kFontRows) {
            if (v != known) {
                continue;
            }
            for (int cell = 0; cell < kCells; ++cell) {
                for (int y = 0; y < kCellHeight; ++y) {
                    for (int x = 0; x < kCellWidth; ++x) {
                        row[y * kFontWidth + cell * kCellWidth + x] =
                            kButtonCells[(cell * kCellHeight + y) * kCellWidth + x];
                    }
                }
            }
            return;
        }
    } else if (w == kIconSize && h == kIconSize) {
        if (hash(texels.data(), w, w, h) == kCard) {
            texels.assign(kDiskIcon, kDiskIcon + static_cast<std::size_t>(w) * h);
        }
    } else if (w == kHalf && h == kHalf) {
        put_pictures(texels);
    }
}

}  // namespace openrac::gsview
