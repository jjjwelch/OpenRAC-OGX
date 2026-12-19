// A VAG file's sound as raw 16-bit samples (the port's own parser and decoder), and its rate.
#include "assets/sound/adpcm.h"
#include "assets/sound/vag.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "vag_pcm in.vag out.raw\n"); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), {});
    try {
        const auto vag = openrac::assets::parse_vag(file);
        const auto samples = openrac::assets::decode_adpcm(vag.body);
        std::FILE* o = std::fopen(argv[2], "wb");
        std::fwrite(samples.data(), 2, samples.size(), o);
        std::fclose(o);
        std::printf("%u %zu\n", vag.header.sample_rate, samples.size());
    } catch (const std::exception& e) { std::fprintf(stderr, "%s: %s\n", argv[1], e.what()); return 1; }
}
