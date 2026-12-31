// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// moby_pose_quick.h. SSE only (the Xbox's Pentium III has no more).

#include "scene/moby_pose_quick.h"

#include <cmath>
#include <cstring>
#include <xmmintrin.h>

namespace openrac::scene {

namespace {

constexpr int kJoints = 0x70;
constexpr std::uint32_t kScratchpad = 0x70000000u;

struct Memory {
    const std::uint8_t* ram;
    std::size_t size;

    // The `bytes` bytes at a game address: null for none, or for what is not plain memory (the port's
    // own regions, which the full evaluator knows).
    const std::uint8_t* at(std::uint32_t address, std::size_t bytes) const {
        if (address >= 0x20000000u && address < 0x40000000u) {
            address &= 0x0FFFFFFFu;  // the uncached mirrors
        }
        return address != 0 && address < size && bytes <= size - address ? ram + address : nullptr;
    }
};

template <typename T>
T read(const std::uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

// A key: its records where the game has them.
struct Key {
    const std::int16_t* quats;
    const std::uint8_t* scales;
    const std::uint8_t* moves;
    int scale_count, move_count;
};

bool read_key(const Memory& m, std::uint32_t address, int joints, Key& key) {
    const std::uint8_t* p = m.at(address, 0x10);

    if (p == nullptr || (address & 3) != 0) {
        return false;
    }
    const unsigned qwc = read<std::uint16_t>(p + 6), quat_bytes = read<std::uint16_t>(p + 8);
    const unsigned scales = read<std::uint16_t>(p + 0xA), moves_at = read<std::uint16_t>(p + 0xC);
    const unsigned moves = read<std::uint16_t>(p + 0xE);

    if (quat_bytes < 8u * static_cast<unsigned>(joints) || quat_bytes > 8u * kJoints || quat_bytes % 8 != 0
        || moves_at != quat_bytes + 8 * scales || qwc != (moves_at + 8 * moves + 15) >> 4
        || m.at(address, 0x10 + 16 * std::size_t{qwc}) == nullptr) {
        return false;
    }
    key = {reinterpret_cast<const std::int16_t*>(p + 0x10), p + 0x10 + quat_bytes, p + 0x10 + moves_at,
           static_cast<int>(scales), static_cast<int>(moves)};
    return true;
}

// A joint before its matrix is made.
struct Local {
    float quat[4], scale[4], move[4];
    int scaled;
};

struct alignas(16) Matrix {
    __m128 row[4];
};

inline __m128 through(const Matrix& m, float x, float y, float z) {
    return _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(m.row[0], _mm_set1_ps(x)), _mm_mul_ps(m.row[1], _mm_set1_ps(y))),
        _mm_mul_ps(m.row[2], _mm_set1_ps(z))
    );
}

// Local's scale at 4.12, its place in the record; the joint is the record's byte 6, its flags byte 7.
inline void scale_of(const std::uint8_t* r, float* to) {
    for (int k = 0; k < 3; ++k) {
        to[k] = static_cast<float>(read<std::uint16_t>(r + 2 * k)) * (1.0f / 4096.0f);
    }
}

// One of the moby's joint modifiers (what turns a head, spins a hologram) on its joint, as
// moby_animation.cpp's compose_modifier (mode 0) and blend_modifier.
void modify(Local& l, const std::uint8_t* node) {
    float mq[4], ms[3], mt[3], q[4], s[3], t[3];
    const float w = read<float>(node + 0xC), u = 1.0f - w;

    std::memcpy(mq, node + 0x10, 16);
    std::memcpy(ms, node + 0x20, 12);
    std::memcpy(mt, node + 0x30, 12);
    std::memcpy(q, l.quat, 16);
    if (node[3] == 0) {
        l.quat[0] = q[3] * mq[0] + mq[3] * q[0] + (q[1] * mq[2] - q[2] * mq[1]);
        l.quat[1] = q[3] * mq[1] + mq[3] * q[1] + (q[2] * mq[0] - q[0] * mq[2]);
        l.quat[2] = q[3] * mq[2] + mq[3] * q[2] + (q[0] * mq[1] - q[1] * mq[0]);
        l.quat[3] = q[3] * mq[3] - (q[0] * mq[0] + q[1] * mq[1] + q[2] * mq[2]);
        for (int k = 0; k < 3; ++k) {
            s[k] = l.scale[k] * ms[k];
            t[k] = l.move[k] + mt[k];
        }
    } else {
        float d = 0.0f, len = 0.0f;
        for (int k = 0; k < 4; ++k) {
            d += (q[k] * u) * (mq[k] * w);
        }
        for (int k = 0; k < 4; ++k) {
            l.quat[k] = d < 0.0f ? q[k] * u - mq[k] * w : q[k] * u + mq[k] * w;
            len += l.quat[k] * l.quat[k];
        }
        if (len > 0.0f) {
            const float by = 1.0f / std::sqrt(len);
            for (int k = 0; k < 4; ++k) {
                l.quat[k] *= by;
            }
        }
        for (int k = 0; k < 3; ++k) {
            s[k] = l.scale[k] * u + ms[k] * w;
            t[k] = l.move[k] * u + mt[k] * w;
        }
    }
    l.scaled = l.scaled || s[0] != 1.0f || s[1] != 1.0f || s[2] != 1.0f;
    std::memcpy(l.scale, s, 12);
    std::memcpy(l.move, t, 12);
}

// `a` and `b` weighted, `b` the shorter way round, brought to unit length; false where that is nothing.
inline bool blend_turn(const float* a, const float* b, float u, float t, float* q) {
    const float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    const float sign = d < 0.0f ? -t : t;
    float len = 0.0f, out[4];

    for (int k = 0; k < 4; ++k) {
        out[k] = a[k] * u + b[k] * sign;
        len += out[k] * out[k];
    }
    if (!(len > 0.0f)) {
        return false;
    }
    const float by = 1.0f / std::sqrt(len);
    for (int k = 0; k < 4; ++k) {
        q[k] = out[k] * by;
    }
    return true;
}

// What a pose layer's key has for a joint: its place (the rest's unless a record moves it), and its
// scale where it has one.
struct Channel {
    float move[3], scale[3];
    bool scaled;
};

void read_channels(const Key& key, const std::uint8_t* rest, const std::uint8_t* list, int count, int n, Channel* to) {
    for (int i = 0; i < count; ++i) {
        if (list[i] < n) {
            std::memcpy(to[list[i]].move, rest + 0x10 * list[i], 12);
            to[list[i]].scaled = false;
        }
    }
    for (int r = 0; r < key.scale_count; ++r) {
        const std::uint8_t* rec = key.scales + 8 * r;

        if (rec[6] < n && (rec[7] & 0x80) != 0) {
            scale_of(rec, to[rec[6]].scale);
            to[rec[6]].scaled = true;
        }
    }
    for (int r = 0; r < key.move_count; ++r) {
        const std::uint8_t* rec = key.moves + 8 * r;

        if (rec[6] < n) {
            for (int k = 0; k < 3; ++k) {
                to[rec[6]].move[k] = static_cast<float>(read<std::int16_t>(rec + 2 * k));
            }
        }
    }
}

// The moby's pose layers (+0x60, the next at +0x1C: Ratchet's arm with a weapon in it), each blended over
// the joints it lists, by its weight: as moby_pose.cpp's read_pose_layers and moby_animation.cpp's
// blend_layer_joint. False: one of them is not plain memory, or not as the full evaluator has it.
bool blend_layers(
    const Memory& m, std::uint32_t node_at, const std::uint8_t* rest, int n, Local* local, const std::uint8_t* need
) {
    static Channel of_a[256], of_b[256];
    int layers = 0, steps = 0;

    for (const std::uint8_t* node; layers < 6 && steps < 64 && (node = m.at(node_at, 0x40)) != nullptr;
         ++steps, node_at = read<std::uint32_t>(node + 0x1C)) {
        const int count = read<std::uint16_t>(node + 2);
        const std::uint8_t* list = count != 0 ? m.at(read<std::uint32_t>(node + 0xC), static_cast<std::size_t>(count)) : nullptr;
        const float weight = read<float>(node + 8);
        float t = read<float>(node + 0x24);
        Key a{}, b{};

        if (count == 0) {
            continue;
        }
        if (count > kJoints || list == nullptr || !read_key(m, read<std::uint32_t>(node + 0x38), n, a)) {
            return false;
        }
        if (!(t > 0.0f && t <= 1.0f)) {
            t = 0.0f;
        }
        if (t != 0.0f && !read_key(m, read<std::uint32_t>(node + 0x3C), n, b)) {
            return false;
        }
        ++layers;
        if (!(weight > 0.0f)) {
            continue;
        }
        const bool plain = node[0x22] == node[0x23] && node[0x21] == node[0x20] + 1;
        const float u = 1.0f - t, rest_of = 1.0f - weight;
        constexpr float kUnit = 1.0f / 32768.0f;

        read_channels(a, rest, list, count, n, of_a);
        if (t != 0.0f) {
            read_channels(b, rest, list, count, n, of_b);
        }
        for (int i = 0; i < count; ++i) {
            const int j = list[i];

            if (j >= n || !need[j]) {
                continue;
            }
            Local& l = local[j];
            Channel c = of_a[j];
            float q[4];

            for (int k = 0; k < 4; ++k) {
                q[k] = static_cast<float>(a.quats[4 * j + k]) * kUnit;
            }
            if (t != 0.0f) {
                const Channel& d = of_b[j];
                float qb[4];

                for (int k = 0; k < 4; ++k) {
                    qb[k] = static_cast<float>(b.quats[4 * j + k]) * kUnit;
                }
                if (plain) {
                    for (int k = 0; k < 4; ++k) {
                        q[k] = q[k] * u + qb[k] * t;
                    }
                } else if (!blend_turn(q, qb, u, t, q)) {
                    return false;
                }
                for (int k = 0; k < 3; ++k) {
                    if (c.scaled && d.scaled) {
                        c.scale[k] = c.scale[k] * u + d.scale[k] * t;
                    } else if (d.scaled) {
                        c.scale[k] = d.scale[k];
                    }
                    c.move[k] = c.move[k] * u + d.move[k] * t;
                }
                c.scaled = c.scaled || d.scaled;
            }
            if (!blend_turn(l.quat, q, rest_of, weight, l.quat)) {
                return false;
            }
            for (int k = 0; k < 3; ++k) {
                if (c.scaled) {
                    l.scale[k] = l.scale[k] * rest_of + c.scale[k] * weight;
                    l.scaled = 1;
                }
                l.move[k] = l.move[k] * rest_of + c.move[k] * weight;
            }
        }
    }
    return true;
}

}  // namespace

int quick_moby_pose(
    const std::uint8_t* ram, std::size_t size, std::uint32_t moby, bool bind, float* out, int room,
    const float** alone, const std::uint8_t* wanted
) {
    const Memory m{ram, size};
    const std::uint8_t* record = m.at(moby, 0x100);
    const std::uint8_t* cls = record != nullptr ? m.at(read<std::uint32_t>(record + 0x24), 0x48) : nullptr;

    if (cls == nullptr) {
        return -1;
    }
    const int n = cls[8];
    const std::uint8_t* fields = record + 0x50;

    if (n == 0 || n >= kJoints || n > room) {
        return -1;
    }
    const std::uint8_t* skeleton = m.at(read<std::uint32_t>(cls + 0x14), 0x40u * static_cast<unsigned>(n));
    const std::uint8_t* rest = m.at(read<std::uint32_t>(cls + 0x18), 0x10u * static_cast<unsigned>(n));

    if (skeleton == nullptr || rest == nullptr) {
        return -1;
    }

    Key a{}, b{};
    const bool has_a = read_key(m, read<std::uint32_t>(fields + 0x18), n, a);
    const bool has_b = read_key(m, read<std::uint32_t>(fields + 0x1C), n, b);
    float t = read<float>(fields + 4);

    if (!has_a && !has_b) {
        return -1;
    }
    if (!has_a) {
        a = b;
    }
    if (!has_a || !has_b || !(t > 0.0f && t <= 1.0f)) {
        t = 0.0f;
    }

    // The joints to work out: those wanted and their parents, which come before them.
    static std::uint8_t need[kJoints];
    if (wanted != nullptr) {
        for (int j = 0; j < n; ++j) {
            need[j] = wanted[j] != 0;
        }
        for (int j = n - 1; j > 0; --j) {
            const std::uint32_t parent = read<std::uint32_t>(rest + 0x10 * j + 0xC);
            if (need[j] && parent >= kScratchpad && (parent - kScratchpad) / 0x40 < static_cast<std::uint32_t>(j)) {
                need[(parent - kScratchpad) / 0x40] = 1;
            }
        }
    } else {
        std::memset(need, 1, sizeof need);
    }

    // Only the game's thread poses mobys.
    static Local local[kJoints];
    static float after[kJoints][3];
    static Matrix pose[kJoints];
    bool any_after = false;
    const float u = 1.0f - t;

    for (int j = 0; j < n; ++j) {
        Local& l = local[j];
        l.scale[0] = l.scale[1] = l.scale[2] = 1.0f;
        l.scaled = 0;
        std::memcpy(l.move, rest + 0x10 * j, 12);
    }

    // The records of one key, or of both, each weighted: a channel only one of them has takes the rest's
    // value (scale 1) for the other.
    if (a.scale_count != 0 || (t != 0.0f && b.scale_count != 0)) {
        for (int pass = 0; pass < (t != 0.0f ? 2 : 1); ++pass) {
            const Key& key = pass == 0 ? a : b;
            const float by = t == 0.0f ? 1.0f : pass == 0 ? u : t;

            for (int r = 0; r < key.scale_count; ++r) {
                const std::uint8_t* rec = key.scales + 8 * r;
                const int j = rec[6];
                float s[3];

                if (j >= n) {
                    continue;
                }
                scale_of(rec, s);
                if ((rec[7] & 0x80) != 0) {
                    for (int k = 0; k < 3; ++k) {
                        local[j].scale[k] += (s[k] - 1.0f) * by;
                    }
                    local[j].scaled = 1;
                } else {
                    if (!any_after) {
                        for (int i = 0; i < n; ++i) {
                            after[i][0] = after[i][1] = after[i][2] = 1.0f;
                        }
                        any_after = true;
                    }
                    for (int k = 0; k < 3; ++k) {
                        after[j][k] += (s[k] - 1.0f) * by;
                    }
                }
            }
        }
    }
    for (int pass = 0; pass < (t != 0.0f ? 2 : 1); ++pass) {
        const Key& key = pass == 0 ? a : b;
        const float by = t == 0.0f ? 1.0f : pass == 0 ? u : t;

        for (int r = 0; r < key.move_count; ++r) {
            const std::uint8_t* rec = key.moves + 8 * r;
            const int j = rec[6];

            if (j >= n) {
                continue;
            }
            for (int k = 0; k < 3; ++k) {
                local[j].move[k] += (static_cast<float>(read<std::int16_t>(rec + 2 * k))
                                     - read<float>(rest + 0x10 * j + 4 * k)) * by;
            }
        }
    }

    // The rotations: one key's as they are; two keys' blended, straight when they follow one another in one
    // sequence, else the shorter way round and brought to unit length.
    constexpr float kUnit = 1.0f / 32768.0f;
    if (t == 0.0f) {
        for (int j = 0; j < n; ++j) {
            if (!need[j]) {
                continue;
            }
            for (int k = 0; k < 4; ++k) {
                local[j].quat[k] = static_cast<float>(a.quats[4 * j + k]) * kUnit;
            }
        }
    } else {
        const bool plain = fields[2] == fields[3] && fields[1] == fields[0] + 1;
        const float ua = u * kUnit, tb = t * kUnit;

        for (int j = 0; j < n; ++j) {
            if (!need[j]) {
                continue;
            }
            const std::int16_t *qa = a.quats + 4 * j, *qb = b.quats + 4 * j;
            float* q = local[j].quat;
            float sign = tb;

            if (!plain) {
                // (A sum of whole numbers; the sign is all that is asked of it.)
                const float d = static_cast<float>(qa[0]) * qb[0] + static_cast<float>(qa[1]) * qb[1]
                                + static_cast<float>(qa[2]) * qb[2] + static_cast<float>(qa[3]) * qb[3];
                if (d < 0.0f) {
                    sign = -tb;
                }
            }
            for (int k = 0; k < 4; ++k) {
                q[k] = static_cast<float>(qa[k]) * ua + static_cast<float>(qb[k]) * sign;
            }
            if (!plain) {
                const float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];

                if (!(len > 0.0f)) {
                    return -1;
                }
                const float by = 1.0f / std::sqrt(len);
                for (int k = 0; k < 4; ++k) {
                    q[k] *= by;
                }
            }
        }
    }

    if (const std::uint32_t layer = read<std::uint32_t>(fields + 0x10);
        layer != 0 && !blend_layers(m, layer, rest, n, local, need)) {
        return -1;
    }

    // The joint modifiers (+0x64, the next at +8), head first.
    {
        std::uint32_t at = read<std::uint32_t>(fields + 0x14);
        int steps = 0, used = 0;

        for (const std::uint8_t* node; (node = m.at(at, 0x40)) != nullptr && used < 32 && steps < 64;
             ++steps, at = read<std::uint32_t>(node + 8)) {
            const std::uint32_t slot = read<std::uint32_t>(node + 4) - kScratchpad;

            if (read<std::uint32_t>(node + 4) >= kScratchpad && (slot & 0x3F) == 0) {
                ++used;
                if (const int j = static_cast<std::uint8_t>(slot / 0x40); j < n && need[j]) {
                    modify(local[j], node);
                }
            }
        }
    }

    // Each joint's matrix after its parent's.
    for (int j = 0; j < n; ++j) {
        if (!need[j]) {
            continue;
        }
        const Local& l = local[j];
        const float x = l.quat[0], y = l.quat[1], z = l.quat[2], w = l.quat[3];
        const float x2 = x + x, y2 = y + y, z2 = z + z;
        const float xw = x2 * w, yw = y2 * w, zw = z2 * w, xx = x2 * x, yx = y2 * x, zx = z2 * x;
        const float yy = y2 * y, zy = z2 * y, zz = z2 * z;
        float r[3][3] = {
            {(1.0f - yy) - zz, yx - zw, zx + yw}, {zw + yx, (1.0f - xx) - zz, zy - xw}, {zx - yw, xw + zy, (1.0f - xx) - yy}
        };
        const std::uint32_t parent = read<std::uint32_t>(rest + 0x10 * j + 0xC);

        if (l.scaled) {
            for (int i = 0; i < 3; ++i) {
                for (int k = 0; k < 3; ++k) {
                    r[i][k] *= l.scale[i];
                }
            }
        }
        if (parent >= kScratchpad && (parent & 0x3F) == 0 && parent - kScratchpad < 0x40u * kJoints) {
            const int p = static_cast<int>((parent - kScratchpad) / 0x40);

            // A parent after its child has no matrix yet.
            if (p >= j) {
                return -1;
            }
            const Matrix& pp = pose[p];
            for (int i = 0; i < 3; ++i) {
                pose[j].row[i] = through(pp, r[i][0], r[i][1], r[i][2]);
            }
            pose[j].row[3] = _mm_add_ps(through(pp, l.move[0], l.move[1], l.move[2]), pp.row[3]);
        } else {
            for (int i = 0; i < 3; ++i) {
                pose[j].row[i] = _mm_setr_ps(r[i][0], r[i][1], r[i][2], 0.0f);
            }
            pose[j].row[3] = _mm_setr_ps(l.move[0], l.move[1], l.move[2], 1.0f);
        }
    }

    // The scales their children do not see.
    if (any_after) {
        for (int j = 0; j < n; ++j) {
            if (!need[j]) {
                continue;
            }
            for (int i = 0; i < 3; ++i) {
                pose[j].row[i] = _mm_mul_ps(pose[j].row[i], _mm_setr_ps(after[j][i], after[j][i], after[j][i], 1.0f));
            }
        }
    }

    // Out, by way of the bind pose's inverse; nothing infinite or not a number.
    const __m128 most = _mm_set1_ps(1.0e12f);
    const __m128 no_sign = _mm_set1_ps(-0.0f);
    int good = 0xF;

    for (int j = 0; j < n; ++j, out += 16) {
        if (!need[j]) {
            continue;
        }
        const Matrix& p = pose[j];
        __m128 row[4] = {p.row[0], p.row[1], p.row[2], p.row[3]};

        if (bind) {
            const float* s = reinterpret_cast<const float*>(skeleton + 0x40 * j);
            for (int i = 0; i < 3; ++i) {
                row[i] = through(p, s[4 * i], s[4 * i + 1], s[4 * i + 2]);
            }
            row[3] = _mm_add_ps(through(p, s[12], s[13], s[14]), p.row[3]);
        }
        for (int i = 0; i < 4; ++i) {
            good &= _mm_movemask_ps(_mm_cmplt_ps(_mm_andnot_ps(no_sign, row[i]), most));
            _mm_storeu_ps(out + 4 * i, row[i]);
        }
    }

    if (alone != nullptr) {
        *alone = reinterpret_cast<const float*>(pose);
    }
    return good == 0xF ? n : -1;
}

}  // namespace openrac::scene
