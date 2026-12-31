#ifdef _WIN32
#include <windows.h> // its min/max macros (no NOMINMAX here) must not break the header
#endif
#include <opus.hpp>

int main()
{
    auto encoder = opus::Encoder::create(48000, 2);
    auto decoder = opus::Decoder::create(48000, 2);
    if (!encoder || !decoder)
        return 1;
    const std::vector<std::int16_t> pcm(encoder->samples(std::chrono::milliseconds(20)));
    const auto packet = encoder->encode(pcm);
    if (!packet)
        return 1;
    const auto back = decoder->decode(*packet);
    return back && back->size() == pcm.size() ? 0 : 1;
}
