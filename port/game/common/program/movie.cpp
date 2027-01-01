// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The game's movies in the window (program::play_movie, openrac_game_play_movie's body in
// program/game_host.cpp): a PSS movie read by sector from the disc's files, its picture shown and
// its sound played, blocking as the game's own player does. Without a window or without the movie
// support (OPENRAC_MOVIES) there is none, and the game goes on as if it had played.
// The player follows ReRAC's movie mode (ISC License): the comment above play_movie credits it.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "common/breadcrumbs.h"
#include "common/log.h"
#include "common/precise_wait.h"
#include "openrac/game_host.h"
#include "program/program.h"

#if defined(OPENRAC_XBOX) && !defined(OPENRAC_FRONTEND)
#include <algorithm>

#include "assets/bytes.h"
#include "assets/sound/pss.h"
#include "media/movie.h"
#include "media/mpeg2.h"
#include "openrac/xbox_gs.h"
#include "openrac/xbox_wide.h"
#include "openrac/xbox_xmv.h"
#endif

#if defined(OPENRAC_FRONTEND) && defined(OPENRAC_MOVIES)
#include "frontend.h"
#include "game/common/frontend/touch_controls.h"
#include "media/movie.h"
#include "platform/audio.h"
#include "settings.h"
#endif

namespace openrac::program {

namespace {

// Whether the movie at sector `lsn` is left out, logged: a custom map or --skip-movies asks for
// no movies.
bool left_out(std::uint32_t lsn) {
    // A custom map that asks for no movies goes on as if this one had been skipped.
    if (openrac_game_map != nullptr && openrac_game_map->skip_movies) {
        log::info("map {}: disc movie at sector {} omitted", openrac_game_map->name, lsn);
        return true;
    }

    // A development run with --skip-movies plays none.
    if (g_options.skip_movies) {
        log::info("movie at sector {}: skipped by --skip-movies (development probe)", lsn);
        return true;  // the same result as the movie player's Start-skip path
    }

    return false;
}

}  // namespace

#if defined(OPENRAC_FRONTEND) && defined(OPENRAC_MOVIES)
namespace {

// Reads the PSS movie of `bytes` bytes at sector `lsn` from the disc's files into `player`, with
// the ADPCM channel `channel`. False, with a warning logged, when it cannot be read or opened.
bool open_movie(
    std::optional<media::MoviePlayer>& player, std::uint32_t lsn, std::uint32_t bytes, int channel
) {
    // The PSS file, by sector from the disc's files (its lump, through the sector map).
    std::vector<std::uint8_t> file(bytes);

    // A movie that runs past the end of the disc's files (2048-byte sectors) is not played.
    if (!openrac_disc_read(static_cast<std::uint64_t>(lsn) * 2048, file.data(), file.size())) {
        log::warn("movie at sector {}: the disc's files end before it does", lsn);
        return false;
    }

    // A file the movie reader cannot open is warned about and not played.
    try {
        player.emplace(media::Movie::open(file, static_cast<std::uint8_t>(channel)));
    } catch (const std::exception& e) {
        log::warn("movie at sector {}: {}", lsn, e.what());
        return false;
    }

    return true;
}

// Logs the movie at sector `lsn` that is about to play: its size, rate and audio channel.
void log_movie(std::uint32_t lsn, const media::MoviePlayer& player) {
    const media::VideoSequence& sequence = player.movie().sequence();

    log::info(
        "movie at sector {}: {}x{}, {}/{} fps, audio channel {}",
        lsn,
        sequence.width,
        sequence.height,
        sequence.fps_num,
        sequence.fps_den,
        player.movie().audio_channel() ? int(*player.movie().audio_channel()) : -1
    );
}

// Opens the sound device for a movie; null, with a warning logged, when there is none.
std::unique_ptr<platform::AudioOutput> open_movie_sound() {
    std::string error;
    auto output = platform::AudioOutput::open(error);

    // With no sound device the movie still plays, silent.
    if (!output) {
        log::warn("movie: no sound ({})", error);
    }

    return output;
}

// Waits for the next blank at the game's tick rate `rate`; the movie's loop calls it on the main
// thread.
void pace(int rate) {
    using namespace std::chrono;
    const auto now = steady_clock::now();

    // On the first blank, or more than 100 ms behind, the clock starts again from now.
    if (g_next_frame.time_since_epoch().count() == 0 || now > g_next_frame + milliseconds(100)) {
        g_next_frame = now;
    }

    // One blank: a second (1000000 microseconds) over the tick rate.
    g_next_frame += microseconds(1000000 / rate);
    precise_wait::until(g_next_frame);
    g_frame++;
}

// The touch pad shows its skip button while Start skips the movie.
struct TouchSkip {
    // Shows the skip button when `on`.
    explicit TouchSkip(bool on) { frontend::touch_controls::set_movie(on); }

    TouchSkip(const TouchSkip&) = delete;
    TouchSkip& operator=(const TouchSkip&) = delete;

    // Hides the skip button.
    ~TouchSkip() { frontend::touch_controls::set_movie(false); }
};

// A movie the game draws itself fills the window (frontend::set_movie_playing).
struct MoviePlaying {
    // Sets the window to the movie when `on`.
    explicit MoviePlaying(bool on) : on(on) { frontend::set_movie_playing(on); }

    MoviePlaying(const MoviePlaying&) = delete;
    MoviePlaying& operator=(const MoviePlaying&) = delete;

    // Sets the window back.
    ~MoviePlaying() {
        // Only a movie this set to playing is set back.
        if (on) {
            frontend::set_movie_playing(false);
        }
    }

    bool on;  // True when the game draws the movie over its own picture.
};

// A movie as it plays: what it reads, where its sound goes, and what it has shown.
struct MovieRun {
    media::MoviePlayer& player;     // The movie; play_movie owns it.
    platform::AudioOutput* output;  // The sound device, or null for a silent movie.
    std::uint32_t lsn;              // The movie's sector, for the log.
    int start_skips;                // Non-zero when Start skips the movie.
    int rate;                       // The game's ticks a second.
    std::size_t per_blank;          // The sound frames of one blank.

    // The game's drawer of the picture, or null when the window shows it.
    void (*overlay)(const std::uint8_t* rgba, int width, int height);

    std::vector<std::int16_t> samples;               // One blank's sound, two channels a frame.
    std::vector<std::uint8_t> rgba;                  // The picture shown, as RGBA.
    std::shared_ptr<const media::VideoFrame> shown;  // The picture shown; null before the first.
    std::uint16_t previous = 0xFFFF;  // no button held; the pad's bits are 0 when pressed
};

// Hands the device the sound of blank `blank` (from 0), and moves `run.shown` on to the picture
// whose time is the one heard now.
void hear_and_pick(MovieRun& run, std::uint64_t blank) {
    // The device gets this blank's sound, at the volume the player set.
    if (run.output != nullptr) {
        run.output->set_gain(settings::output_gain());
        const std::size_t got = run.player.read_audio(run.samples);

        // The audio stream can end before the video does.
        if (got > 0) {
            run.output->queue(std::span<const std::int16_t>(run.samples.data(), got * 2));
        }
    }

    // The time heard is what was handed over less what the device still holds.
    const std::uint64_t handed = (blank + 1) * run.per_blank;

    const std::uint64_t held =
        run.output != nullptr ? static_cast<std::uint64_t>(run.output->queued_frames()) : 0;

    const double heard =
        static_cast<double>(handed > held ? handed - held : 0) / platform::kAudioRate;
    auto frame = run.player.frame_at(heard);

    // No new picture yet keeps the last one up.
    if (frame) {
        run.shown = frame;
    }
}

// Draws the picture shown, by the game or in the window, and runs or paces the blank of a game
// that draws it. Leaves the program when the window was closed.
void draw_blank(MovieRun& run) {
    // Nothing is drawn before the first picture is decoded.
    if (run.shown) {
        media::frame_to_rgba(*run.shown, run.rgba);

        // The game draws the picture itself, or the window shows it; a closed window leaves.
        if (run.overlay != nullptr) {
            run.overlay(run.rgba.data(), int(run.shown->width), int(run.shown->height));
        } else if (!frontend::show_picture(
                       run.rgba.data(), int(run.shown->width), int(run.shown->height), 0.0f
                   )) {
            leave();
        }
    }

    // The list the game's player sends each blank (the picture and what it draws over it), as
    // a tick of the game: end_game_tick draws it, reads the window and paces the blank.
    if (run.overlay != nullptr && run.shown) {
        end_game_tick();
    } else if (run.overlay != nullptr) {
        // With no picture yet there is no tick to draw, so the blank is only paced.
        pace(run.rate);
    }
}

// Reads the pad on blank `blank` (from 0). True, logged, when Start is freshly pressed on a movie
// Start may skip.
bool start_skipped(MovieRun& run, std::uint64_t blank) {
    // Start skips when pressed during the movie: what is held as it starts is not a press.
    std::uint16_t buttons = 0xFFFF;  // no button held until the pad is read
    std::uint8_t analog[4];

    openrac_game_pad_through_mods(0, &buttons, analog);  // a mod's key bound to Start skips too

    // What is held on the first blank counts as held before, so it does not skip.
    if (blank == 0) {
        run.previous = buttons;
    }

    // Start is bit 0x0008 of the pad, 0 while pressed (documented).
    const bool start_now = (buttons & 0x0008) == 0;
    const bool start_before = (run.previous & 0x0008) == 0;

    run.previous = buttons;

    // Only a movie the game lets Start skip ends on a fresh press.
    if (run.start_skips && start_now && !start_before) {
        crash::breadcrumb(crash::BreadcrumbThread::Main, "movie skip requested");
        log::info("movie at sector {}: Start pressed (pad {:#06x})", run.lsn, buttons);
        return true;
    }

    return false;
}

// Plays the movie a blank at a time until the video ends or Start skips it. Returns 1 when
// skipped, 0 when played to the end.
int run_blanks(MovieRun& run) {
    // One pass a vertical blank; it ends when the video ends or Start skips it.
    for (std::uint64_t blank = 0;; ++blank) {
        hear_and_pick(run, blank);

        // The last picture has been shown: the fade below follows.
        if (run.player.video_finished()) {
            return 0;
        }

        draw_blank(run);

        // A fresh press of Start ends the movie here.
        if (start_skipped(run, blank)) {
            return 1;
        }

        // A movie the window shows itself is paced here, once a blank.
        if (run.overlay == nullptr) {
            pace(run.rate);  // The overlay path already paced the blank above.
        }
    }
}

// FadeToBlack(4) over the last picture, then its closing black blank. A game that draws the
// picture itself is left on its last frame, which the game's own transition then follows.
void fade_out(MovieRun& run) {
    // Only a movie that showed a picture has one to fade.
    if (run.shown) {
        crash::breadcrumb(crash::BreadcrumbThread::Main, "movie fade-out started");
    }

    // Four fade steps and the black blank, only for a movie the window showed itself.
    for (int step = 0; step <= 4 && run.shown && run.overlay == nullptr; ++step) {
        frontend::show_picture(
            run.rgba.data(),
            int(run.shown->width),
            int(run.shown->height),
            step >= 4 ? 1.0f : float(step + 1) / 4.0f
        );
        pace(run.rate);
    }
}

}  // namespace
#endif

#if defined(OPENRAC_XBOX) && !defined(OPENRAC_FRONTEND)
namespace {

// The Xbox's movie: its picture only (the Xbox plays no sound yet), shown through the GS mailbox
// as one texture over the whole frame. The disc's file is read a piece at a time and only its
// video kept (a whole PSS file and its streams at once would not fit beside the game).
constexpr std::uint32_t kMovieTexture = 0x7FFFFF01u;

// The XMV made from the movie at `lsn` (xbox/tools/movies: D:\data\xbox\movies\NNN.xmv, NNN the
// movie's file on the disc, lumps/global/mpeg/NNN.bin, which the sector map names): empty if none.
std::string xmv_path_for(std::uint32_t lsn) {
    static std::vector<std::pair<std::uint32_t, std::string>> movies;  // first sector, number
    static bool read = false;
    if (!read) {
        read = true;
        if (std::FILE* f = std::fopen("D:\\data\\iso_data\\rac1\\sectors.tsv", "rb")) {
            char line[512];
            while (std::fgets(line, sizeof line, f)) {
                unsigned long first = 0, count = 0, size = 0;
                char name[400];
                if (std::sscanf(line, "%lu\t%lu\t%lu\t%399s", &first, &count, &size, name) != 4) {
                    continue;
                }
                const char* at = std::strstr(name, "global/mpeg/");
                if (at != nullptr) {
                    std::string number(at + 12);
                    if (const auto dot = number.find('.'); dot != std::string::npos) {
                        number.resize(dot);
                    }
                    movies.emplace_back(static_cast<std::uint32_t>(first), number);
                }
            }
            std::fclose(f);
        }
    }
    for (const auto& [first, number] : movies) {
        if (first == lsn) {
            // The one made from the HD collection's first (bik_to_xmv.py). The disc has each movie twice, at 30
            // and at 25 frames a second; of the HD ones there is one for both, by the second's number.
            static constexpr struct {
                int from, to, by;
            } kTwice[] = {{0, 0, 1}, {2, 20, 19}, {40, 51, 12}, {64, 66, 3}, {70, 73, 5}, {80, 83, 4}};
            int n = std::atoi(number.c_str());
            for (const auto& t : kTwice) {
                if (n >= t.from && n <= t.to) {
                    n += t.by;
                    break;
                }
            }
            char hd[64];
            std::snprintf(hd, sizeof hd, "D:\\data\\xbox\\movies_hd\\%03d.xmv", n);
            // One made 16:9, for the widescreen picture.
            char wide[64];
            std::snprintf(wide, sizeof wide, "D:\\data\\xbox\\movies_wide\\%03d.xmv", n);
            openrac_xbox_movie_wide = 0;
            if (openrac_xbox_wide != 0) {
                if (std::FILE* f = std::fopen(wide, "rb")) {
                    std::fclose(f);
                    openrac_xbox_movie_wide = 1;
                    return wide;
                }
            }
            for (const std::string& path : {std::string(hd), "D:\\data\\xbox\\movies\\" + number + ".xmv"}) {
                if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
                    std::fclose(f);
                    return path;
                }
            }
            return {};
        }
    }
    return {};
}

// The movie as XMV, streamed (xbox/platform/xmv_movie.c): picture and sound. -1 when there is no
// XMV for it (the PSS is played instead), else whether it was skipped.
int play_movie_xmv(std::uint32_t lsn, int start_skips) {
    const std::string path = xmv_path_for(lsn);
    if (path.empty()) {
        return -1;
    }
    // The first one starts as the console's picture mode has just changed, and a television (or an
    // HDMI adapter) shows nothing for a few seconds after that: the start of the logos was lost.
    // Black until it has settled.
    static bool settled = false;
    if (!settled) {
        settled = true;
        openrac_gs_draw black{};
        black.sx1 = 511;
        black.sy1 = 447;
        black.count = 6;
        const openrac_gs_vertex at[6] = {
            {0, 0, 0, 0, 0, 1, 0x80000000u},   {512, 0, 0, 0, 0, 1, 0x80000000u},   {0, 448, 0, 0, 0, 1, 0x80000000u},
            {512, 0, 0, 0, 0, 1, 0x80000000u}, {512, 448, 0, 0, 0, 1, 0x80000000u}, {0, 448, 0, 0, 0, 1, 0x80000000u},
        };
        openrac_xbox_gs_submit(512, 448, at, 6, &black, 1, nullptr, 0, nullptr, nullptr, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
    }
    int w = 0, h = 0;
    double fps = 30.0;
    XmvMovie* movie = openrac_xmv_open(path.c_str(), &w, &h, &fps);
    if (movie == nullptr) {
        log::warn("movie at sector {}: {} would not open; the PSS instead", lsn, path);
        return -1;
    }
    openrac_xbox_gs_expect_nothing("a movie");
    log::info("movie at sector {}: {} ({}x{}, {:.2f} fps, {})", lsn, path, w, h, fps,
              openrac_xmv_has_sound(movie) ? "with sound" : "no sound");

    openrac_gs_draw draw{};
    draw.texture = kMovieTexture;
    draw.tfx = 1;
    draw.tcc = 0;
    draw.linear = 1;
    draw.clamp_u = draw.clamp_v = 1;
    draw.sx1 = static_cast<std::uint16_t>(w - 1);
    draw.sy1 = static_cast<std::uint16_t>(h - 1);
    draw.first = 0;
    draw.count = 6;
    const float u1 = 1.0f, v1 = 1.0f;
    const openrac_gs_vertex corner[4] = {
        {0, 0, 0, 0, 0, 1, 0x80808080u},
        {static_cast<float>(w), 0, 0, u1, 0, 1, 0x80808080u},
        {0, static_cast<float>(h), 0, 0, v1, 1, 0x80808080u},
        {static_cast<float>(w), static_cast<float>(h), 0, u1, v1, 1, 0x80808080u},
    };
    const openrac_gs_vertex quad[6] = {corner[0], corner[1], corner[2], corner[1], corner[3], corner[2]};

    const auto start = std::chrono::steady_clock::now();
    std::uint16_t previous = 0xFFFF;
    std::uint64_t decoded = 0, presented = 0;
    double decode_ms = 0.0, decode_most = 0.0;
    int skipped = 0;
    for (;;) {
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto due = static_cast<std::uint64_t>(now * fps);
        // Behind the clock (the sound keeps time on its own): frames decoded without being shown
        // until caught up, at most two before one is shown.
        int r = 1;
        for (int k = 0; k < 2 && decoded + 1 < due && r == 1; ++k) {
            r = openrac_xmv_skip_frame(movie);
            decoded += r == 1 ? 1 : 0;
        }
        if (r != 1) {
            break;
        }
        // Two bytes a pixel, brightness and colour apart: the chip makes the colours.
        auto* yuy2 = static_cast<std::uint8_t*>(std::malloc(static_cast<std::size_t>(w) * h * 2));
        if (yuy2 == nullptr) {
            break;
        }
        const auto began = std::chrono::steady_clock::now();
        r = openrac_xmv_next_frame(movie, yuy2);
        const double spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count() * 1000.0;
        decode_ms += spent;
        decode_most = std::max(decode_most, spent);
        if (r != 1) {
            std::free(yuy2);
            break;
        }
        ++decoded;
        const std::uint32_t drawn = openrac_xbox_gs_drawn();
        openrac_xbox_gs_upload_yuy2(kMovieTexture, w, h, yuy2);
        // To be seen a set time after its place in the movie, whatever its decoding took.
        openrac_xbox_gs_show(openrac_xbox_pace_movie(
            static_cast<double>(decoded - 1) / fps + 0.045
                - std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
            1.0 / fps
        ));
        openrac_xbox_gs_submit(w, h, quad, 6, &draw, 1, nullptr, 0, nullptr, nullptr, nullptr);
        ++presented;
        const auto asked = std::chrono::steady_clock::now();
        while (openrac_xbox_gs_drawn() == drawn
               && std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(50)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        std::uint16_t buttons = 0xFFFF;
        std::uint8_t analog[4];
        openrac_game_pad_through_mods(0, &buttons, analog);
        const bool start_now = (buttons & 0x0008) == 0, start_before = (previous & 0x0008) == 0;
        previous = buttons;
        if (start_skips && start_now && !start_before) {
            skipped = 1;
            break;
        }
        const double next_at = static_cast<double>(decoded) / fps;
        const double left = next_at - std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (left > 0.002) {
            std::this_thread::sleep_for(std::chrono::duration<double>(left - 0.001));
        }
    }
    float loudest = 0.0f;
    float volume = 0.0f;
    int again = 0;
    if (openrac_xmv_sound_report(movie, &loudest, &again, &volume)) {
        log::info("movie at sector {}: its sound came out at {:.1f} dBFS at most, played at {:.1f} dB{}", lsn,
                  loudest > 0.0f ? 20.0f * std::log10(loudest) : -144.0f, volume,
                  again ? ", begun again after a silence" : "");
    }
    openrac_xmv_close(movie);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    log::info("movie at sector {}: {} after {} frames in {:.1f} s ({:.1f} frames a second decoded, {:.1f} shown; {:.1f} ms a frame, {:.1f} at most)", lsn,
              skipped ? "skipped" : "played", decoded, took, took > 0 ? decoded / took : 0.0,
              took > 0 ? presented / took : 0.0, presented > 0 ? decode_ms / presented : 0.0, decode_most);
    openrac_xbox_gs_evict(kMovieTexture);
    return skipped;
}

int play_movie_xbox(std::uint32_t lsn, std::uint32_t bytes, int start_skips) {
    if (const int xmv = play_movie_xmv(lsn, start_skips); xmv >= 0) {
        return xmv;
    }
    if (!openrac_disc_available() || bytes == 0) {
        return 0;
    }

    // The video's stream, read and split from the file a 512 KB piece (whole 2048-byte packs) at
    // a time as the decoder needs it: only about a megabyte of it is held at once.
    struct Reader {
        std::uint32_t lsn, bytes, at = 0;
        std::vector<std::uint8_t> piece = std::vector<std::uint8_t>(512u * 1024u);
        bool failed = false;
    };
    auto reader = std::make_shared<Reader>();
    reader->lsn = lsn;
    reader->bytes = bytes;
    auto feed = [reader](std::vector<std::uint8_t>& out) -> bool {
        Reader& r = *reader;
        if (r.failed || r.at >= r.bytes) {
            return false;
        }
        const std::uint32_t n = std::min<std::uint32_t>(static_cast<std::uint32_t>(r.piece.size()), r.bytes - r.at);
        if (!openrac_disc_read(static_cast<std::uint64_t>(r.lsn) * 2048 + r.at, r.piece.data(), n)) {
            log::warn("movie at sector {}: the disc's files end before it does", r.lsn);
            r.failed = true;
            return false;
        }
        r.at += n;
        try {
            assets::PssStreams streams =
                assets::demux_pss(assets::ByteView(std::span<const std::uint8_t>(r.piece.data(), n)));
            out.insert(out.end(), streams.video.begin(), streams.video.end());
        } catch (const std::exception& e) {
            log::warn("movie at sector {}: {}", r.lsn, e.what());
            r.failed = true;
            return false;
        }
        return r.at < r.bytes;
    };

    std::optional<media::Mpeg2Decoder> decoder;
    std::optional<media::VideoSequence> sequence;
    try {
        std::vector<std::uint8_t> first;
        feed(first);
        decoder.emplace(std::move(first));
        decoder->set_feed(feed);
        sequence = decoder->sequence();
    } catch (const std::exception& e) {
        log::warn("movie at sector {}: {}", lsn, e.what());
        return 0;
    }
    if (!sequence || sequence->width == 0 || sequence->height == 0 || sequence->width > 1024 || sequence->height > 1024) {
        log::warn("movie at sector {}: no usable sequence header", lsn);
        return 0;
    }
    const int w = static_cast<int>(sequence->width), h = static_cast<int>(sequence->height);
    int tw = 1, th = 1;
    while (tw < w) tw *= 2;
    while (th < h) th *= 2;
    const double fps = sequence->fps() > 1.0 ? sequence->fps() : 25.0;
    log::info("movie at sector {}: {}x{}, {:.2f} fps, a {} KB file (no sound on the Xbox yet)", lsn, w, h, fps, bytes / 1024);

    // The frame's one draw: the texture over the whole frame, as it is (DECAL), no blending.
    openrac_gs_draw draw{};
    draw.texture = kMovieTexture;
    draw.tfx = 1;
    draw.tcc = 0;
    draw.linear = 1;
    draw.clamp_u = draw.clamp_v = 1;
    draw.sx1 = static_cast<std::uint16_t>(w - 1);
    draw.sy1 = static_cast<std::uint16_t>(h - 1);
    draw.first = 0;
    draw.count = 6;
    const float u1 = static_cast<float>(w) / tw, v1 = static_cast<float>(h) / th;
    const openrac_gs_vertex corner[4] = {
        {0, 0, 0, 0, 0, 1, 0x80808080u},
        {static_cast<float>(w), 0, 0, u1, 0, 1, 0x80808080u},
        {0, static_cast<float>(h), 0, 0, v1, 1, 0x80808080u},
        {static_cast<float>(w), static_cast<float>(h), 0, u1, v1, 1, 0x80808080u},
    };
    const openrac_gs_vertex quad[6] = {corner[0], corner[1], corner[2], corner[1], corner[3], corner[2]};

    std::uint64_t presented = 0;
    // Where the movie is: the frames handed out and the B pictures stepped over.
    const std::size_t skipped_at_start = decoder->stats().skipped_b;
    auto position = [&]() -> std::uint64_t {
        return decoder->stats().frames_out + (decoder->stats().skipped_b - skipped_at_start);
    };
    const auto start = std::chrono::steady_clock::now();
    std::uint16_t previous = 0xFFFF;
    std::uint64_t shown = 0;
    int skipped = 0;

    for (;;) {
        // The frames due by now decoded (every one: the next ones are predicted from them), the
        // last of them shown.
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto due = static_cast<std::uint64_t>(now * fps);
        // More than a frame behind the clock: B pictures are stepped over until it has caught
        // up. At most two frames are decoded before one is shown, so a decoder that cannot keep
        // up still shows every other frame instead of chasing the clock with none.
        decoder->set_skip_b(due > position() + 1);
        std::shared_ptr<const media::VideoFrame> frame;
        bool ended = false;
        int decoded = 0;
        do {
            std::shared_ptr<const media::VideoFrame> next;
            try {
                next = decoder->next_frame();
            } catch (const std::exception& e) {
                log::warn("movie at sector {}: {}", lsn, e.what());
                next = nullptr;
            }
            if (!next) {
                ended = true;
                break;
            }
            frame = std::move(next);
            ++shown;
            ++decoded;
        } while (position() <= due && decoded < 2);

        if (frame) {
            // Straight to the chip's order (B low) in a buffer the picture takes: one pass, no
            // copies. Each chroma pair serves a 2x2 block.
            auto* argb = static_cast<std::uint32_t*>(std::malloc(static_cast<std::size_t>(tw) * th * 4));
            if (argb != nullptr) {
                const int fw = std::min(w, static_cast<int>(frame->width)) & ~1;
                const int fh = std::min(h, static_cast<int>(frame->height)) & ~1;
                const std::size_t fwid = frame->width, cw = frame->width / 2;
                for (int y = 0; y < fh; y += 2) {
                    const std::uint8_t* y0 = frame->y.data() + y * fwid;
                    const std::uint8_t* y1 = y0 + fwid;
                    const std::uint8_t* cb = frame->cb.data() + (y / 2) * cw;
                    const std::uint8_t* cr = frame->cr.data() + (y / 2) * cw;
                    std::uint32_t* o0 = argb + static_cast<std::size_t>(y) * tw;
                    std::uint32_t* o1 = o0 + tw;
                    for (int x = 0; x < fw; x += 2) {
                        const int u = cb[x / 2] - 128, v = cr[x / 2] - 128;
                        const int rr = 104'597 * v, gg = -25'675 * u - 53'279 * v, bb = 132'201 * u;
                        const std::uint8_t ys[4] = {y0[x], y0[x + 1], y1[x], y1[x + 1]};
                        std::uint32_t px[4];
                        for (int k = 0; k < 4; ++k) {
                            const int l = (ys[k] - 16) * 76'309 + 32'768;
                            const int r = std::clamp((l + rr) >> 16, 0, 255);
                            const int g = std::clamp((l + gg) >> 16, 0, 255);
                            const int b = std::clamp((l + bb) >> 16, 0, 255);
                            px[k] = 0xFF000000u | (static_cast<std::uint32_t>(r) << 16) | (static_cast<std::uint32_t>(g) << 8)
                                    | static_cast<std::uint32_t>(b);
                        }
                        o0[x] = px[0];
                        o0[x + 1] = px[1];
                        o1[x] = px[2];
                        o1[x + 1] = px[3];
                    }
                    std::memset(o0 + fw, 0, static_cast<std::size_t>(tw - fw) * 4);
                    std::memset(o1 + fw, 0, static_cast<std::size_t>(tw - fw) * 4);
                }
                std::memset(argb + static_cast<std::size_t>(fh) * tw, 0, static_cast<std::size_t>(th - fh) * tw * 4);
                const std::uint32_t drawn = openrac_xbox_gs_drawn();
                openrac_xbox_gs_upload_argb(kMovieTexture, tw, th, argb);
                openrac_xbox_gs_submit(w, h, quad, 6, &draw, 1, nullptr, 0, nullptr, nullptr, nullptr);
                ++presented;
                // The picture's thread sits below this one: give it the processor until it has
                // put this frame up (or 50 ms), or a busy decoder starves it and the movie stalls.
                const auto asked = std::chrono::steady_clock::now();
                while (openrac_xbox_gs_drawn() == drawn
                       && std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(50)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
        if (ended) {
            break;
        }

        // Start skips, when the game lets it.
        std::uint16_t buttons = 0xFFFF;
        std::uint8_t analog[4];
        openrac_game_pad_through_mods(0, &buttons, analog);
        const bool start_now = (buttons & 0x0008) == 0, start_before = (previous & 0x0008) == 0;
        previous = buttons;
        if (start_skips && start_now && !start_before) {
            skipped = 1;
            break;
        }

        // Ahead of the clock: wait for the next frame's time.
        const double next_at = static_cast<double>(position()) / fps;
        const double left = next_at - std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (left > 0.002) {
            std::this_thread::sleep_for(std::chrono::duration<double>(left - 0.001));
        }
    }

    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    log::info("movie at sector {}: {} after {} frames in {:.1f} s ({:.1f} frames a second decoded, {:.1f} shown)", lsn,
              skipped ? "skipped" : "played", shown, took, took > 0 ? shown / took : 0.0,
              took > 0 ? presented / took : 0.0);
    openrac_xbox_gs_evict(kMovieTexture);
    return skipped;
}

}  // namespace
#endif

/*
 * The movie player, after ReRAC's movie mode (crates/rc-game/src/movie_player.rs,
 * crates/rc-engine/src/movie_render.rs; ISC License, Copyright (c) 2026 ReRAC contributors):
 * the audio is the clock. Each vertical blank hands the device one blank's worth of the movie's
 * 48 kHz audio, and the picture shown is the one whose time holds the sample being heard (what has
 * been handed over less what the device still holds), so picture and sound cannot drift apart.
 * When the video ends (or is skipped) the last picture stays up for the console's FadeToBlack(4).
 */
int play_movie(
    uint32_t lsn,
    uint32_t bytes,
    int channel,
    int start_skips,
    void (*overlay)(const std::uint8_t* rgba, int width, int height)
) {
    // A movie left out goes on as if it had been skipped: the movie player's Start-skip result.
    if (left_out(lsn)) {
        return 1;
    }
#if defined(OPENRAC_FRONTEND) && defined(OPENRAC_MOVIES)
    // With no window, no disc files or an empty movie there is nothing to show: the game goes on.
    if (!g_window || !openrac_disc_available() || bytes == 0) {
        return 0;
    }

    std::optional<media::MoviePlayer> player;

    // A movie that cannot be read or opened is not played; open_movie said why.
    if (!open_movie(player, lsn, bytes, channel) || !player) {
        return 0;
    }

    log_movie(lsn, *player);
    std::unique_ptr<platform::AudioOutput> output = open_movie_sound();

    // One blank's worth of the movie's sound, two channels a frame.
    const int rate = tick_rate();
    const std::size_t per_blank = static_cast<std::size_t>(platform::kAudioRate / rate);

    MovieRun run{
        *player,
        output.get(),
        lsn,
        start_skips,
        rate,
        per_blank,
        overlay,
        std::vector<std::int16_t>(per_blank * 2),
        {},
        {}
    };
    const TouchSkip touch_skip(start_skips != 0);
    const MoviePlaying movie_playing(overlay != nullptr);
    const int skipped = run_blanks(run);

    fade_out(run);

    // The device stops playing what is left of the movie's sound.
    if (output) {
        output->pause(true);
    }

    crash::breadcrumb(crash::BreadcrumbThread::Main, "movie returning to game");
    log::info("movie at sector {}: {}", lsn, skipped ? "skipped" : "played");
    return skipped;
#elif defined(OPENRAC_XBOX)
    (void)channel;
    (void)overlay;
    return play_movie_xbox(lsn, bytes, start_skips);
#else
    (void)lsn;
    (void)bytes;
    (void)channel;
    (void)start_skips;
    (void)overlay;
    return 0;
#endif
}

}  // namespace openrac::program
