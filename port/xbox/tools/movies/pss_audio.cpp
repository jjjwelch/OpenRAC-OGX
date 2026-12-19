// Writes a PSS movie's audio as raw 16-bit stereo 48 kHz (the port's own demuxer and decoder).
#include "media/movie.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "pss_audio in.pss out.raw\n"); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), {});
    try {
        auto movie = openrac::media::Movie::open(file, 0);
        const auto& a = movie.audio();
        std::FILE* o = std::fopen(argv[2], "wb");
        std::fwrite(a.data(), 2, a.size(), o);
        std::fclose(o);
        std::printf("%s: %zu frames, fps %.3f, audio %zu samples (from %u Hz)\n", argv[1],
                    (size_t)0, movie.fps(), a.size() / 2, movie.audio_rate());
    } catch (const std::exception& e) { std::fprintf(stderr, "%s: %s\n", argv[1], e.what()); return 1; }
}
