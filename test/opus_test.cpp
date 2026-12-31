#undef NDEBUG // keep asserts in Release builds
#include <opus.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#include <cstdlib>
#endif

// The wrapper must give the same packets, the same samples and the same error codes as the raw C API, above all on bad
// input. Every comparison runs both on objects of their own that got the same calls before.
// Deliberate differences (fixes):
//  1. Encoder: a float sample that is NaN, infinite or over 100 gives bad_arg. C may encode silence in place of the
//     frame: it does when the squares of its samples, after a filter, add up to 1e9.
//  2. Encoder: buffer_too_small when the bitrate is too low for any sound at that frame length. C gives packets of
//     empty frames and says nothing.
//  3. encodeInto: C never gets more room than maxPacketSize. It puts an array of the size of the room on the stack
//     (a crash from about 1 MB). The packets are the same, but for the padding of Rate::Constant with maxBitrate.
//  4. encodeInto without any room: buffer_too_small, in C bad_arg.
//  5. setBitrate outside 500..750000 for each channel: bad_arg. C takes the nearest one.
//  6. A number of samples that is not a multiple of the channels cannot be told to C; the wrapper gives bad_arg.
//  7. decode() of an empty packet: invalid_packet. For C it is a lost one; here that is conceal().
//  8. conceal() and recover() of more than 120 ms: bad_arg. C puts an array of that size on the stack.
//  9. decodeInto with too little room for a packet: always buffer_too_small. C gives bad_arg for no room at all.
// 10. Packets over INT32_MAX bytes: invalid_packet. The length would wrap in C.
// 11. A moved-from object: invalid_state. C would crash.

using namespace std::chrono_literals;
using opus::Bytes;
using opus::errc;
using opus::Input;
using std::chrono::microseconds;

static std::mt19937 rng(1);
static int below(int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); }

struct Destroy {
    void operator()(OpusEncoder* e) const { opus_encoder_destroy(e); }
    void operator()(OpusDecoder* d) const { opus_decoder_destroy(d); }
};
using CEncoder = std::unique_ptr<OpusEncoder, Destroy>;
using CDecoder = std::unique_ptr<OpusDecoder, Destroy>;

static CEncoder cEncoder(int rate, int channels, opus::Application a)
{
    int error = 1;
    CEncoder e(opus_encoder_create(rate, channels, static_cast<int>(a), &error));
    assert(e && error == OPUS_OK);
    return e;
}
static CDecoder cDecoder(int rate, int channels)
{
    int error = 1;
    CDecoder d(opus_decoder_create(rate, channels, &error));
    assert(d && error == OPUS_OK);
    return d;
}

// For raw calls: opus.h forbids NULL also where nothing is read or written.
template <class T>
static T* notNull(T* p)
{
    static std::remove_const_t<T> none{};
    return p ? p : &none;
}

static int cEncode(OpusEncoder* e, const std::vector<std::int16_t>& pcm, int frame, std::uint8_t* out, int room)
{
    return opus_encode(e, notNull(pcm.data()), frame, out, room);
}
static int cEncode(OpusEncoder* e, const std::vector<float>& pcm, int frame, std::uint8_t* out, int room)
{
    return opus_encode_float(e, notNull(pcm.data()), frame, out, room);
}
static int cDecode(OpusDecoder* d, const std::uint8_t* p, int n, std::vector<std::int16_t>& out, int frame, int fec)
{
    return opus_decode(d, p, n, out.data(), frame, fec);
}
static int cDecode(OpusDecoder* d, const std::uint8_t* p, int n, std::vector<float>& out, int frame, int fec)
{
    return opus_decode_float(d, p, n, out.data(), frame, fec);
}

static opus_int32 cGet(OpusEncoder* e, int request)
{
    opus_int32 value = -12345;
    assert(opus_encoder_ctl(e, request, &value) == OPUS_OK);
    return value;
}

template <class T>
static bool failed(const opus::Result<T>& r, std::error_code code)
{
    return !r && r.error().code == code && !r.error().message.empty();
}
// The wrapper's error is the C one, or neither failed.
template <class T>
static bool sameError(const opus::Result<T>& r, int c)
{
    return c < 0 ? failed(r, static_cast<errc>(c)) : r.has_value();
}

template <class T>
static bool sameSamples(const std::vector<T>& a, const std::vector<T>& b, std::size_t n)
{
    return a.size() == n && b.size() >= n && (n == 0 || std::memcmp(a.data(), b.data(), n * sizeof(T)) == 0);
}

// Sound of several kinds, going on from call to call.
class Source {
public:
    Source(int rate, int channels) : rate_(rate), channels_(channels) {}
    int kind = 0; // silence, noise, tone, voice-like, very quiet noise

    std::vector<float> floats(std::size_t frame)
    {
        std::vector<float> pcm;
        for (std::size_t i = 0; i < frame; ++i, ++t_) {
            const double t = t_ / rate_, noise = below(20001) / 10000.0 - 1;
            double x = 0;
            if (kind == 1)
                x = 0.6 * noise;
            else if (kind == 2)
                x = 0.5 * std::sin(6.283185307 * 440 * t);
            else if (kind == 3) {
                for (int h = 1; h < 15; ++h)
                    x += 0.2 / h * std::sin(6.283185307 * 130 * h * t);
                x = x * std::max<double>(0, std::sin(20 * t)) + 0.01 * noise;
            } else if (kind == 4)
                x = 0.0003 * noise;
            for (int c = 0; c < channels_; ++c)
                pcm.push_back(static_cast<float>(c == 0 ? x : 0.7 * x));
        }
        return pcm;
    }
    template <class Sample>
    std::vector<Sample> get(std::size_t frame)
    {
        std::vector<Sample> pcm;
        for (const float f : floats(frame))
            pcm.push_back(std::is_same_v<Sample, float> ? static_cast<Sample>(f) : static_cast<Sample>(f * 32767));
        return pcm;
    }

private:
    int rate_, channels_;
    double t_ = 0;
};

static const int rates[] = {8000, 12000, 16000, 24000, 48000};
static const int units[] = {1, 2, 4, 8, 16, 24, 32, 40, 48}; // the legal frames, in 2.5 ms
static const opus::Application applications[] = {opus::Application::Voip, opus::Application::Audio,
                                                 opus::Application::LowDelay};

// Every packet the encoder test makes, for the decoder test.
static std::vector<Bytes> corpus;

static void testErrors()
{
    for (int c = -9; c <= 1; ++c)
        assert(opus::category().message(c) == opus_strerror(c));
    assert(opus::category().name() == std::string_view("opus"));
    const std::pair<errc, int> codes[] = {
        {errc::bad_arg, -1},       {errc::buffer_too_small, -2}, {errc::internal_error, -3}, {errc::invalid_packet, -4},
        {errc::unimplemented, -5}, {errc::invalid_state, -6},    {errc::alloc_fail, -7}};
    for (const auto& [e, value] : codes) {
        const std::error_code code = e;
        assert(code.value() == value && code.category() == opus::category() && code == e);
        assert((code == std::errc::invalid_argument) == (e == errc::bad_arg));
        assert((code == std::errc::not_enough_memory) == (e == errc::alloc_fail));
    }
    try {
        opus::orThrow(opus::packetInfo(Input()));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == errc::invalid_packet && std::string(e.what()) == opus_strerror(OPUS_INVALID_PACKET));
    }
    try {
        opus::orThrow(opus::Encoder::create(44100, 2));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == errc::bad_arg && std::string(e.what()).find("48000 Hz") != std::string::npos);
    }
}

static void testInput()
{
    static_assert(!std::is_constructible_v<Input, char*> && !std::is_constructible_v<Input, const char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t> && !std::is_constructible_v<Input, char (&)[4]>);
    static_assert(!std::is_copy_constructible_v<opus::Encoder> && !std::is_copy_constructible_v<opus::Decoder>);
    using opus::Application, opus::Bandwidth, opus::Signal;
    static_assert(int(Application::Voip) == OPUS_APPLICATION_VOIP &&
                  int(Application::Audio) == OPUS_APPLICATION_AUDIO &&
                  int(Application::LowDelay) == OPUS_APPLICATION_RESTRICTED_LOWDELAY);
    static_assert(int(Signal::Auto) == OPUS_AUTO && int(Signal::Voice) == OPUS_SIGNAL_VOICE &&
                  int(Signal::Music) == OPUS_SIGNAL_MUSIC);
    static_assert(int(Bandwidth::Auto) == OPUS_AUTO && int(Bandwidth::Narrow) == OPUS_BANDWIDTH_NARROWBAND &&
                  int(Bandwidth::Medium) == OPUS_BANDWIDTH_MEDIUMBAND &&
                  int(Bandwidth::Wide) == OPUS_BANDWIDTH_WIDEBAND &&
                  int(Bandwidth::SuperWide) == OPUS_BANDWIDTH_SUPERWIDEBAND &&
                  int(Bandwidth::Full) == OPUS_BANDWIDTH_FULLBAND);
    static_assert(opus::autoBitrate == OPUS_AUTO && opus::maxBitrate == OPUS_BITRATE_MAX);
    const std::string text("\xfc\xff\xfe", 3);
    const Bytes bytes(text.begin(), text.end()), none;
    const std::array<std::uint8_t, 3> array{0xfc, 0xff, 0xfe};
    const char raw[3] = {'\xfc', '\xff', '\xfe'}; // no NUL at the end: all of it
    for (const Input& in : {Input(text), Input(std::string_view(text)), Input("\xfc\xff\xfe"), Input(raw),
                            Input(bytes), Input(array), Input(bytes.data(), bytes.size()),
                            Input(bytes.begin(), bytes.end())})
        assert(Bytes(in.begin(), in.end()) == bytes);
    assert(Input(none).empty() && Input(none.begin(), none.end()).empty() && Input("").empty());
}

static void testCreate()
{
    for (const int rate : {INT_MIN, -1, 0, 1, 7999, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 48001,
                           96000, 192000, INT_MAX})
        for (const int channels : {INT_MIN, -1, 0, 1, 2, 3, 255, INT_MAX}) {
            for (const int app : {0, 2047, 2048, 2049, 2050, 2051, 2054, INT_MAX}) {
                int error = 1;
                const CEncoder c(opus_encoder_create(rate, channels, app, &error));
                const auto e = opus::Encoder::create(rate, channels, static_cast<opus::Application>(app));
                assert(sameError(e, error) && e.has_value() == (c != nullptr));
                if (e) {
                    const auto l = cGet(c.get(), OPUS_GET_LOOKAHEAD_REQUEST);
                    assert(e->lookahead() == (app == 2051 ? 2500us : 6500us));
                    assert(e->samples(e->lookahead()) == static_cast<std::size_t>(l * channels));
                }
            }
            int error = 1;
            const CDecoder c(opus_decoder_create(rate, channels, &error));
            const auto d = opus::Decoder::create(rate, channels);
            assert(sameError(d, error) && d.has_value() == (c != nullptr));
        }
    const auto e = opus::Encoder::create(48000, 2);
    assert(e->samples(20ms) == 1920 && e->samples(2500us) == 240 && e->samples(0ms) == 0 && e->samples(-20ms) == 0);
    assert(e->samples(1h) == 345'600'000);
    assert(opus::Decoder::create(12000, 1)->samples(2500us) == 30);
}

// One random setting on both; the error codes must agree too.
static void set(opus::Encoder& e, OpusEncoder* c, int channels)
{
    const auto both = [&](const opus::Result<void>& r, int request, int value) {
        assert(sameError(r, opus_encoder_ctl(c, request, opus_int32{value})));
    };
    const auto of = [](std::initializer_list<int> values) {
        return values.begin()[below(static_cast<int>(values.size()))];
    };
    int v = 0;
    switch (below(12)) {
    case 0:
    case 1:
        v = of({500, 501, 2000, 6000, 9000, 12000, 16000, 24000, 32000, 48000, 64000, 128000, 256000, 510000, 750000,
                channels * 750000, opus::autoBitrate, opus::maxBitrate, 0, -2, -999});
        both(e.setBitrate(v), OPUS_SET_BITRATE_REQUEST, v);
        break;
    case 2: {
        const auto rate = static_cast<opus::Rate>(below(3));
        v = rate != opus::Rate::Variable;
        both(e.setRate(rate), OPUS_SET_VBR_REQUEST, rate != opus::Rate::Constant);
        assert(opus_encoder_ctl(c, OPUS_SET_VBR_CONSTRAINT_REQUEST, opus_int32{v}) == OPUS_OK);
        break;
    }
    case 3:
        v = of({-1, 0, 1, 4, 5, 6, 7, 9, 10, 11, INT_MIN});
        both(e.setComplexity(v), OPUS_SET_COMPLEXITY_REQUEST, v);
        break;
    case 4:
        v = of({OPUS_AUTO, OPUS_AUTO, 1100, 1101, 1102, 1103, 1104, 1105, 1106, 0});
        both(e.setBandwidth(static_cast<opus::Bandwidth>(v)), OPUS_SET_BANDWIDTH_REQUEST, v);
        break;
    case 5:
        v = of({OPUS_AUTO, 1100, 1101, 1102, 1103, 1104, 1105, 1105, 1106});
        both(e.setMaxBandwidth(static_cast<opus::Bandwidth>(v)), OPUS_SET_MAX_BANDWIDTH_REQUEST, v);
        break;
    case 6:
        v = of({OPUS_AUTO, 3000, 3001, 3002, 3003});
        both(e.setSignal(static_cast<opus::Signal>(v)), OPUS_SET_SIGNAL_REQUEST, v);
        break;
    case 7:
        v = of({-1, 0, 5, 20, 100, 101});
        both(e.setExpectedLoss(v), OPUS_SET_PACKET_LOSS_PERC_REQUEST, v);
        break;
    case 8:
        v = below(2);
        both(e.setFec(v == 1), OPUS_SET_INBAND_FEC_REQUEST, 2 * v);
        break;
    case 9:
        v = below(2);
        both(e.setDtx(v == 1), OPUS_SET_DTX_REQUEST, v);
        break;
    case 10:
        if (below(4) == 0)
            assert(e.reset() && opus_encoder_ctl(c, OPUS_RESET_STATE) == OPUS_OK);
        break;
    default: break;
    }
}

// Frame sizes as opus_packet_parse gives them; empty for an invalid packet.
static std::vector<int> frameSizes(const Bytes& p)
{
    opus_int16 sizes[48];
    const int n = opus_packet_parse(notNull(p.data()), static_cast<opus_int32>(p.size()), nullptr, nullptr, sizes,
                                    nullptr);
    return n < 0 ? std::vector<int>() : std::vector<int>(sizes, sizes + n);
}

static int mute = 0; // how often fix 2 was met

// What the wrapper must give when C gave r and wrote p. starved: the packet is empty, but not because of DTX.
static void samePacket(const opus::Result<Bytes>& got, int r, Bytes p, bool starved)
{
    if (r < 0) {
        assert(sameError(got, r));
        return;
    }
    p.resize(static_cast<std::size_t>(r));
    const auto sizes = frameSizes(p);
    assert(!sizes.empty());
    const int largest = *std::max_element(sizes.begin(), sizes.end());
    assert(opus::hasSound(p) == (largest > 1));
    if (starved) { // fix 2
        assert(failed(got, errc::buffer_too_small) && got.error().message.find("bitrate") != std::string::npos);
        ++mute;
        return;
    }
    assert(got && *got == p);
    corpus.push_back(p);
}

template <class Sample>
static void encodeBoth(opus::Encoder& e, OpusEncoder* c, const std::vector<Sample>& pcm, int channels, int room)
{
    const int frame = static_cast<int>(pcm.size()) / channels;
    // C does not say whether an empty packet is DTX. So a copy of the encoder gets the same frame without DTX. (opus.h
    // says that memcpy makes a copy.)
    std::vector<std::max_align_t> twin(static_cast<std::size_t>(opus_encoder_get_size(channels)) /
                                           sizeof(std::max_align_t) + 1);
    std::memcpy(twin.data(), c, static_cast<std::size_t>(opus_encoder_get_size(channels)));
    // With Rate::Constant and maxBitrate C pads as far as there is room; else it gives the same for any room from
    // maxPacketSize on (fix 3).
    opus_int32 bitrate = 0;
    opus_encoder_ctl(c, OPUS_GET_BITRATE_REQUEST, &bitrate);
    const int cRoom = room >= static_cast<int>(opus::maxPacketSize) && cGet(c, OPUS_GET_VBR_REQUEST) ? 50000
                      : std::min(room, static_cast<int>(opus::maxPacketSize));
    Bytes p(static_cast<std::size_t>(cRoom));
    const int r = cEncode(c, pcm, frame, p.data(), cRoom);
    const auto empty = [](const Bytes& packet, int size) {
        return size > 0 && opus::detail::largestFrame(Input(packet.data(), static_cast<std::size_t>(size))) == 0;
    };
    bool starved = empty(p, r);
    if (starved && cGet(c, OPUS_GET_DTX_REQUEST)) {
        const auto copy = reinterpret_cast<OpusEncoder*>(twin.data());
        assert(opus_encoder_ctl(copy, OPUS_SET_DTX_REQUEST, opus_int32{0}) == OPUS_OK);
        Bytes q(p.size());
        starved = empty(q, cEncode(copy, pcm, frame, q.data(), cRoom));
    }
    if (room == static_cast<int>(opus::maxPacketSize)) {
        samePacket(e.encode(pcm), r, p, starved);
        return;
    }
    Bytes out(static_cast<std::size_t>(room) + 8, 0xee);
    const auto n = e.encodeInto(pcm, opus::span<std::uint8_t>(out.data(), static_cast<std::size_t>(room)));
    assert(std::all_of(out.end() - 8, out.end(), [](std::uint8_t b) { return b == 0xee; }));
    if (n) {
        out.resize(*n);
        samePacket(out, r, p, starved);
    } else {
        samePacket(opus::unexpected<opus::Error>(n.error()), r, p, starved);
    }
}

static void testEncode(int runs)
{
    for (int run = 0; run < runs; ++run) {
        const int rate = rates[run % 5], channels = 1 + run / 5 % 2;
        const auto application = applications[run % 3];
        auto e = opus::Encoder::create(rate, channels, application);
        const auto c = cEncoder(rate, channels, application);
        assert(e);
        Source source(rate, channels);
        int frame = units[below(9)] * rate / 400;
        for (int i = 0; i < 40; ++i) {
            if (below(6) == 0)
                frame = units[below(9)] * rate / 400;
            if (below(8) == 0)
                source.kind = below(5);
            if (i == 0 || below(4) == 0)
                for (int k = 0; k < 3; ++k)
                    set(*e, c.get(), channels);
            const int rooms[] = {1, 2, 3, 20, 100, 1275, 1276, 1277, 1500, 100000};
            const int room = below(3) == 0 ? rooms[below(10)] : static_cast<int>(opus::maxPacketSize);
            if (below(2))
                encodeBoth(*e, c.get(), source.get<float>(static_cast<std::size_t>(frame)), channels, room);
            else
                encodeBoth(*e, c.get(), source.get<std::int16_t>(static_cast<std::size_t>(frame)), channels, room);
        }
    }
    assert(mute > 0);
}

// DTX and too few bytes look the same in C: both give empty frames. Around the least bitrate and the least room, in a
// pause, the wrapper must tell them apart for every frame.
static void testStarved(int steps)
{
    for (int run = 0; run < 24; ++run) {
        const int rate = rates[run % 5], channels = 1 + run / 5 % 2;
        const auto application = applications[run % 3];
        auto e = opus::Encoder::create(rate, channels, application);
        const auto c = cEncoder(rate, channels, application);
        const auto set = [&](const opus::Result<void>& r, int request, int value) {
            assert(r && opus_encoder_ctl(c.get(), request, opus_int32{value}) == OPUS_OK);
        };
        set(e->setDtx(true), OPUS_SET_DTX_REQUEST, 1);
        if (run / 3 % 2)
            set(e->setRate(opus::Rate::Constant), OPUS_SET_VBR_REQUEST, 0);
        Source source(rate, channels);
        const std::size_t samples = corpus.size();
        const int before = mute;
        for (int i = 0; i < steps; ++i) {
            const int low = 500 + 100 * below(100);
            const int bitrate = below(8) ? low : below(2) ? opus::autoBitrate : opus::maxBitrate;
            if (i > 20)
                set(e->setBitrate(bitrate), OPUS_SET_BITRATE_REQUEST, bitrate);
            const int room = i > 20 && below(3) == 0 ? 1 + below(40) : static_cast<int>(opus::maxPacketSize);
            const int frame = (i > 20 ? units[below(9)] : 8) * rate / 400;
            encodeBoth(*e, c.get(), source.get<std::int16_t>(static_cast<std::size_t>(frame)), channels, room);
        }
        assert(mute > before && corpus.size() > samples); // both kinds were met
        corpus.resize(samples);                           // too much silence for the decoder test
    }
    // autoBitrate is always enough, also right after a longer frame, for which it is lower (8500 at 8000 Hz).
    auto shorter = opus::Encoder::create(8000, 1);
    assert(shorter->setDtx(true));
    for (int i = 0; i < 3; ++i)
        assert(shorter->encode(std::vector<std::int16_t>(960)));
    const auto pause = shorter->encode(std::vector<std::int16_t>(20));
    assert(pause && !opus::hasSound(*pause));
    // Somebody lowers the bitrate or the room too far, notices the error, and undoes it.
    for (const int channels : {1, 2})
        for (const bool byRoom : {false, true}) {
            auto e = opus::Encoder::create(48000, channels, opus::Application::Voip);
            const std::vector<std::int16_t> silence(e->samples(20ms));
            assert(e->setDtx(true));
            const auto fails = [&](int frames, std::size_t room) {
                int failures = 0;
                Bytes out(room);
                for (int i = 0; i < frames; ++i)
                    failures += failed(e->encodeInto(silence, out), errc::buffer_too_small);
                return failures;
            };
            assert(fails(20, 1000) == 0 && !opus::hasSound(*e->encode(silence))); // in a pause
            assert(byRoom || e->setBitrate(500));
            assert(fails(80, byRoom ? 2 : 1000) == 80);
            assert(byRoom || e->setBitrate(64000));
            assert(fails(50, 1000) == 0);
        }
}

// Lengths that are no frame. Afterwards the encoder must go on as if nothing had happened.
template <class Sample>
static void testFrameLength(int rate, int channels)
{
    auto e = opus::Encoder::create(rate, channels);
    const auto c = cEncoder(rate, channels, opus::Application::Audio);
    Source source(rate, channels);
    source.kind = 3;
    Bytes p(4000);
    for (int frame = 0; frame <= rate / 25 * 3 + 2; ++frame) {
        const auto off = [&](int most) { // by at most this many samples from a legal length
            return std::any_of(std::begin(units), std::end(units),
                               [&](int u) { return std::abs(u * rate / 400 - frame) <= most; });
        };
        const bool legal = off(0);
        if (!off(2) && frame % 97 != 0)
            continue;
        const auto pcm = source.get<Sample>(static_cast<std::size_t>(frame));
        const int r = cEncode(c.get(), pcm, frame, p.data(), 4000);
        assert((r > 0) == legal);
        const auto got = e->encode(pcm);
        assert(sameError(got, r) && (r < 0 || *got == Bytes(p.begin(), p.begin() + r)));
        if (channels == 2) { // fix 6
            auto odd = pcm;
            odd.push_back(0);
            assert(failed(e->encode(odd), errc::bad_arg));
        }
    }
    const auto none = e->encode(opus::span<const Sample>());
    assert(failed(none, errc::bad_arg) && none.error().message.find("120 ms") != std::string::npos);
    // The size of a buffer in bytes instead of samples, or a whole file.
    assert(failed(e->encode(std::vector<Sample>(e->samples(20ms) * 2 + 2)), errc::bad_arg));
    assert(failed(e->encode(std::vector<Sample>(e->samples(10s))), errc::bad_arg));
    if constexpr (sizeof(std::size_t) > 4) { // a length that would wrap to a legal frame; only the size is looked at
        const std::vector<Sample> pcm(e->samples(20ms));
        const std::size_t wraps = (std::size_t{1} << 32) * static_cast<std::size_t>(channels) + pcm.size();
        assert(failed(e->encode(opus::span<const Sample>(pcm.data(), wraps)), errc::bad_arg));
    }
}

static void testBadFloats()
{
    auto e = opus::Encoder::create(48000, 2);
    const auto c = cEncoder(48000, 2, opus::Application::Audio);
    Source source(48000, 2);
    source.kind = 2;
    Bytes p(4000);
    const float inf = std::numeric_limits<float>::infinity();
    for (const float bad : {std::numeric_limits<float>::quiet_NaN(), inf, -inf, 100.01f, -100.01f, 32767.0f, 1e30f}) {
        for (const std::size_t at : {0, 777, 1919}) {
            auto pcm = source.floats(960);
            const float good = pcm[at];
            pcm[at] = bad;
            const auto r = e->encode(pcm); // fix 1
            assert(failed(r, errc::bad_arg) && r.error().message.find("full scale") != std::string::npos);
            pcm[at] = good; // the encoder has not seen the bad one
            const int n = opus_encode_float(c.get(), pcm.data(), 960, p.data(), 4000);
            assert(e->encode(pcm) == Bytes(p.begin(), p.begin() + n));
        }
    }
    // Why: C gives silence for a tone on the scale of 16-bit samples.
    auto d = opus::Decoder::create(48000, 2);
    float loudest = 0;
    for (int i = 0; i < 20; ++i) {
        auto pcm = source.floats(960);
        for (float& s : pcm)
            s *= 32767;
        const int n = opus_encode_float(c.get(), pcm.data(), 960, p.data(), 4000);
        const auto sound = d->decode<float>(Bytes(p.begin(), p.begin() + n));
        if (i > 5)
            for (const float s : *sound)
                loudest = std::max<float>(loudest, std::fabs(s));
    }
    assert(loudest < 1e-6f);
    // 100 itself is taken, and heard, for all frame lengths and applications.
    for (const auto application : applications)
        for (const int u : units) {
            auto loud = opus::Encoder::create(48000, 2, application);
            auto back = opus::Decoder::create(48000, 2);
            loudest = 0;
            for (int i = 0; i < 4; ++i) {
                std::vector<float> pcm(static_cast<std::size_t>(u * 240));
                for (std::size_t k = 0; k < pcm.size(); ++k)
                    pcm[k] = k / 40 % 2 ? 100.0f : -100.0f;
                const auto packet = loud->encode(pcm);
                const auto sound = back->decode<float>(*packet);
                for (const float s : *sound)
                    loudest = std::max<float>(loudest, std::fabs(s));
            }
            assert(loudest > 0.5f);
        }
}

static void testSettingLimits()
{
    for (const int channels : {1, 2}) {
        auto e = opus::Encoder::create(48000, channels);
        const auto c = cEncoder(48000, channels, opus::Application::Audio);
        const int top = 750000 * channels;
        for (const int bad : {1, 499, top + 1, INT_MAX}) { // fix 5
            assert(failed(e->setBitrate(bad), errc::bad_arg));
            assert(opus_encoder_ctl(c.get(), OPUS_SET_BITRATE_REQUEST, opus_int32{bad}) == OPUS_OK);
        }
        for (const int bad : {0, -2, INT_MIN})
            assert(failed(e->setBitrate(bad), errc::bad_arg) &&
                   opus_encoder_ctl(c.get(), OPUS_SET_BITRATE_REQUEST, opus_int32{bad}) == OPUS_BAD_ARG);
        assert(e->setBitrate(500) && e->setBitrate(top));
    }
    // Fix 2 for every frame length: with the lowest bitrate C sends nothing to hear, with 12000 it does.
    Bytes p(4000);
    for (const int u : units) {
        const auto c = cEncoder(48000, 1, opus::Application::Audio);
        auto e = opus::Encoder::create(48000, 1);
        Source source(48000, 1);
        source.kind = 2;
        const auto pcm = source.get<std::int16_t>(static_cast<std::size_t>(u * 120));
        opus_encoder_ctl(c.get(), OPUS_SET_BITRATE_REQUEST, opus_int32{500});
        const int n = opus_encode(c.get(), pcm.data(), u * 120, p.data(), 4000);
        assert(n > 0 && n <= 2 && !opus::hasSound(Input(p.data(), static_cast<std::size_t>(n))));
        assert(e->setBitrate(500) && failed(e->encode(pcm), errc::buffer_too_small));
        assert(e->setBitrate(12000));
        const auto packet = e->encode(pcm);
        assert(packet && opus::hasSound(*packet));
    }
    // Room: none at all, and far more than C can take. Too little for any sound is an error too.
    auto e = opus::Encoder::create(48000, 2);
    const auto c = cEncoder(48000, 2, opus::Application::Audio);
    Source source(48000, 2);
    source.kind = 1;
    assert(e->setBitrate(128000) && opus_encoder_ctl(c.get(), OPUS_SET_BITRATE_REQUEST, opus_int32{128000}) == OPUS_OK);
    const auto pcm = source.floats(5760);
    assert(failed(e->encodeInto(pcm, opus::span<std::uint8_t>()), errc::buffer_too_small)); // fix 4
    assert(opus_encode_float(c.get(), pcm.data(), 5760, p.data(), 0) == OPUS_BAD_ARG);
    std::uint8_t two[2];
    assert(failed(e->encodeInto(pcm, two), errc::buffer_too_small));
    assert(opus_encode_float(c.get(), pcm.data(), 5760, two, 2) == 2);
    Bytes huge(16 << 20); // fix 3
    const auto n = e->encodeInto(pcm, huge);
    const int r = opus_encode_float(c.get(), pcm.data(), 5760, p.data(), 4000);
    assert(n && static_cast<int>(*n) == r && std::equal(p.begin(), p.begin() + r, huge.begin()));
    // The largest packets there are: 6 full frames of one size need only 2 bytes of headers; Constant pads.
    assert(e->setBitrate(opus::maxBitrate) && e->encode(pcm)->size() == 6 * 1275 + 2);
    assert(e->setRate(opus::Rate::Constant) && e->encode(pcm)->size() == opus::maxPacketSize);
}

static void testPacketInfo(const Bytes& p)
{
    const auto info = opus::packetInfo(p);
    const auto sizes = frameSizes(p);
    if (sizes.empty()) {
        assert(failed(info, errc::invalid_packet) && !opus::hasSound(p));
        return;
    }
    const auto length = static_cast<opus_int32>(p.size());
    const int samples = opus_packet_get_nb_samples(p.data(), length, 48000);
    assert(info && samples > 0 && info->frames == opus_packet_get_nb_frames(p.data(), length));
    assert(info->duration == microseconds(samples * 1000 / 48) && info->duration % 2500us == 0us);
    assert(info->silentFrames == std::count_if(sizes.begin(), sizes.end(), [](int size) { return size <= 1; }));
    assert(opus::hasSound(p) == (info->silentFrames < info->frames));
    assert(info->channels == opus_packet_get_nb_channels(p.data()));
    assert(static_cast<int>(info->bandwidth) == opus_packet_get_bandwidth(p.data()));
    assert(info->fec == (opus_packet_has_lbrr(p.data(), length) == 1));
}

static void testPackets()
{
    testPacketInfo({});
    for (int toc = 0; toc < 256; ++toc) {
        const auto t = static_cast<std::uint8_t>(toc);
        testPacketInfo({t});
        testPacketInfo({t, 0xff});
        testPacketInfo({t, 0x80, 0x55});
        for (int second = 0; second < 256; ++second)
            testPacketInfo({t, static_cast<std::uint8_t>(second), 1, 2, 3, 4, 5});
        for (const std::size_t size : {1275u, 1276u, 1277u, 2551u, 2552u, 2553u}) {
            Bytes p(size, 0x05);
            p[0] = t;
            testPacketInfo(p);
        }
    }
}

// Decodes on both, and compares. fresh: throw both decoders away sometimes, so that packets meet every state.
class Decoders {
public:
    Decoders(int rate, int channels)
        : rate_(rate), channels_(channels), d_(opus::orThrow(opus::Decoder::create(rate, channels))),
          c_(cDecoder(rate, channels))
    {
    }

    template <class Sample>
    void decode(const Bytes& packet)
    {
        std::vector<Sample> raw(d_.samples(120ms));
        std::vector<Sample> out(d_.samples(120ms));
        const bool into = below(2);
        if (into && below(4) == 0 && opus::packetInfo(packet)) { // too little room: nothing happens, in C too
            const std::size_t need = d_.samples(opus::packetInfo(packet)->duration);
            assert(failed(d_.decodeInto(packet, opus::span<Sample>(out.data(), need - 1)), errc::buffer_too_small));
            const int r = cDecode(c_.get(), packet.data(), static_cast<int>(packet.size()), raw,
                                  static_cast<int>(need) / channels_ - 1, 0);
            assert(r == OPUS_BUFFER_TOO_SMALL);
            assert(failed(d_.decodeInto(packet, opus::span<Sample>()), errc::buffer_too_small)); // fix 9
        }
        const int r = packet.empty() ? OPUS_INVALID_PACKET // fix 7
                                     : cDecode(c_.get(), packet.data(), static_cast<int>(packet.size()), raw,
                                               static_cast<int>(raw.size()) / channels_, 0);
        const auto size = static_cast<std::size_t>(r < 0 ? 0 : r * channels_);
        if (into) {
            const auto n = d_.decodeInto(packet, out);
            assert(sameError(n, r) && (!n || *n == size));
            out.resize(size);
            assert(sameSamples(out, raw, size));
        } else {
            const auto got = d_.decode<Sample>(packet);
            assert(sameError(got, r) && (!got || sameSamples(*got, raw, size)));
        }
        compared += r > 0;
    }

    // packet: the one after the gap, or empty to conceal
    template <class Sample>
    void lost(const Bytes* next, microseconds duration)
    {
        std::vector<Sample> raw(d_.samples(120ms));
        const auto got = next ? d_.recover<Sample>(*next, duration) : d_.conceal<Sample>(duration);
        const bool legal = duration > 0us && duration <= 120ms && duration % 2500us == 0us;
        int r = OPUS_BAD_ARG;
        if (next && frameSizes(*next).empty())
            r = OPUS_INVALID_PACKET;
        else if (legal) // C is not asked for more than 120 ms (fix 8)
            r = cDecode(c_.get(), next ? next->data() : nullptr, next ? static_cast<int>(next->size()) : 0, raw,
                        static_cast<int>(d_.samples(duration)) / channels_, next != nullptr);
        assert(sameError(got, r));
        assert(!got || sameSamples(*got, raw, d_.samples(duration)));
    }

    int compared = 0;

private:
    int rate_, channels_;
    opus::Decoder d_;
    CDecoder c_;
};

static Bytes damaged(Bytes p)
{
    switch (below(5)) {
    case 0: p.resize(static_cast<std::size_t>(below(static_cast<int>(p.size()) + 1))); break;
    case 1: p.assign(static_cast<std::size_t>(1 + below(300)), 0); [[fallthrough]];
    case 2:
        for (auto& b : p)
            if (below(3))
                b = static_cast<std::uint8_t>(rng());
        break;
    case 3: p.push_back(static_cast<std::uint8_t>(rng())); break;
    default: p[static_cast<std::size_t>(below(static_cast<int>(p.size())))] ^= static_cast<std::uint8_t>(1 << below(8));
    }
    return p;
}

static int testDecode()
{
    int compared = 0;
    const microseconds odd[] = {0us,      -2500us,    1us,    2499us, 2501us, 122500us, 1'000'000h, microseconds::max(),
                                microseconds::min()};
    for (int run = 0; run < 10; ++run) { // rates and channels other than the encoder's
        Decoders both(rates[run % 5], 1 + run / 5);
        for (std::size_t i = static_cast<std::size_t>(run); i < corpus.size(); i += 5) {
            const Bytes p = below(4) == 0 ? damaged(corpus[i]) : corpus[i];
            testPacketInfo(p);
            const auto gap = below(12) == 0 ? odd[below(9)] : units[below(9)] * 2500us;
            const int what = i < 10 ? 1 + below(2) : below(8); // starts with a lost packet
            if (what == 1)
                below(2) ? both.lost<float>(nullptr, gap) : both.lost<std::int16_t>(nullptr, gap);
            if (what == 2)
                below(2) ? both.lost<float>(&p, gap) : both.lost<std::int16_t>(&p, gap);
            below(2) ? both.decode<float>(p) : both.decode<std::int16_t>(p);
        }
        both.decode<float>({});
        compared += both.compared;
    }
    // Cut at every byte.
    Decoders both(48000, 2);
    for (const std::size_t i : {corpus.size() / 7, corpus.size() / 3, corpus.size() / 2, corpus.size() - 1})
        for (std::size_t n = 0; n < std::min<std::size_t>(corpus[i].size(), 400); ++n)
            both.decode<std::int16_t>(Bytes(corpus[i].begin(), corpus[i].begin() + static_cast<std::ptrdiff_t>(n)));
    return compared + both.compared;
}

static void testGaps()
{
    auto d = opus::Decoder::create(48000, 2);
    // Silence before the first packet.
    const auto first = d->conceal<float>(20ms);
    assert(first && *first == std::vector<float>(1920, 0.0f));
    std::vector<float> f(20000);
    std::vector<std::int16_t> s(20000);
    const Bytes packet = corpus.back();
    for (const std::size_t bad : {0, 1, 239, 241, 11519, 11521, 11760, 20000}) {
        const auto r = d->concealInto(opus::span<float>(f.data(), bad));
        assert(failed(r, errc::bad_arg) && r.error().message.find("2.5 to 120 ms") != std::string::npos);
        assert(failed(d->concealInto(opus::span<std::int16_t>(s.data(), bad)), errc::bad_arg));
        assert(failed(d->recoverInto(packet, opus::span<float>(f.data(), bad)), errc::bad_arg));
        assert(failed(d->recoverInto(packet, opus::span<std::int16_t>(s.data(), bad)), errc::bad_arg));
    }
    f.assign(f.size(), 7);
    assert(d->concealInto(opus::span<float>(f.data(), 11520)) && f[11519] == 0 && f[11520] == 7);
    assert(failed(d->recover({}, 20ms), errc::invalid_packet));
    assert(d->reset());
    if constexpr (sizeof(std::size_t) > 4) { // fix 10: a length that would wrap to the right one; nothing is read
        const Input wraps(packet.data(), (std::size_t{1} << 32) + packet.size());
        assert(failed(opus::packetInfo(wraps), errc::invalid_packet) && !opus::hasSound(wraps));
        assert(failed(d->decode(wraps), errc::invalid_packet) && failed(d->recover(wraps, 20ms), errc::invalid_packet));
    }
}

// The part of the sound that is this tone, 0..1, and its amplitude.
static std::pair<double, double> tone(const std::vector<float>& pcm, int channels, int channel, double hz)
{
    double re = 0, im = 0, all = 0, n = 0;
    for (int i = channel; i < static_cast<int>(pcm.size()); i += channels, ++n) {
        const double x = static_cast<double>(pcm[static_cast<std::size_t>(i)]);
        const double phase = 6.283185307179586 * hz * n / 48000;
        re += x * std::cos(phase);
        im += x * std::sin(phase);
        all += x * x;
    }
    const double power = (re * re + im * im) * 2 / n;
    return {power / all, std::sqrt(power * 2 / n)};
}

// Sound, not only equal bytes: a tone comes back as the same tone, at the same place, the left one left.
template <class Sample>
static void testTone(opus::Application application, microseconds frame, int bitrate)
{
    auto e = opus::Encoder::create(48000, 2, application);
    auto d = opus::Decoder::create(48000, 2);
    assert(e->setBitrate(bitrate));
    const double scale = std::is_same_v<Sample, float> ? 1 : 32767;
    std::vector<Sample> in;
    std::vector<float> out;
    for (int i = 0; i < 48000; ++i)
        for (const double hz : {440.0, 1000.0})
            in.push_back(static_cast<Sample>(scale * 0.4 * std::sin(6.283185307179586 * hz * i / 48000)));
    const std::size_t n = e->samples(frame);
    for (std::size_t at = 0; at + n <= in.size(); at += n) {
        const auto packet = e->encode(opus::span<const Sample>(in.data() + at, n));
        const auto sound = d->decode<Sample>(*packet);
        for (const Sample s : *sound)
            out.push_back(static_cast<float>(s / scale));
    }
    out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(d->samples(e->lookahead())));
    double error = 0, signal = 0;
    for (std::size_t i = 9600; i < out.size(); ++i) {
        const double x = static_cast<double>(in[i]) / scale, y = static_cast<double>(out[i]);
        error += (x - y) * (x - y);
        signal += x * x;
    }
    assert(error < signal / 30); // about 15 dB; it is over the signal when the sound is a few samples off
    const std::vector<float> middle(out.begin() + 9600, out.begin() + 9600 + 48000); // half a second
    const auto [left, leftSize] = tone(middle, 2, 0, 440);
    const auto [right, rightSize] = tone(middle, 2, 1, 1000);
    assert(left > 0.98 && right > 0.98 && std::fabs(leftSize - 0.4) < 0.04 && std::fabs(rightSize - 0.4) < 0.04);
}

// Music stays music with FEC, however much gets lost: no packet uses the methods made for speech.
static void testMusicWithFec()
{
    auto e = opus::Encoder::create(48000, 2);
    assert(e->setBitrate(128000) && e->setExpectedLoss(20) && e->setFec(true) && e->setSignal(opus::Signal::Music));
    Source source(48000, 2);
    source.kind = 2;
    for (int i = 0; i < 50; ++i)
        assert(e->encode(source.get<float>(960))->front() & 0x80); // the bit for CELT, RFC 6716 section 3.1
}

// A lost packet of speech: the copy in the next one is closer to what was lost than concealing.
static void testRecover()
{
    auto e = opus::Encoder::create(16000, 1, opus::Application::Voip);
    assert(e->setFec(true) && e->setExpectedLoss(30) && e->setBitrate(24000) && e->setSignal(opus::Signal::Voice));
    Source source(16000, 1);
    source.kind = 3;
    std::vector<Bytes> packets;
    for (int i = 0; i < 100; ++i)
        packets.push_back(*e->encode(source.get<std::int16_t>(320)));
    assert(opus::packetInfo(packets[50])->fec && opus::packetInfo(packets[50])->duration == 20ms);
    double recovered = 0, concealed = 0;
    for (std::size_t lost = 20; lost < 90; lost += 3) {
        auto whole = opus::Decoder::create(16000, 1);
        auto a = opus::Decoder::create(16000, 1), b = opus::Decoder::create(16000, 1);
        for (std::size_t i = 0; i < lost; ++i)
            assert(whole->decode(packets[i]) && a->decode(packets[i]) && b->decode(packets[i]));
        const auto truth = whole->decode(packets[lost]);
        const auto copy = a->recover(packets[lost + 1], 20ms);
        const auto guess = b->conceal(20ms);
        for (std::size_t i = 0; i < truth->size(); ++i) {
            recovered += std::pow((*truth)[i] - (*copy)[i], 2);
            concealed += std::pow((*truth)[i] - (*guess)[i], 2);
        }
    }
    assert(recovered < concealed / 2);
}

static void testDtx()
{
    using opus::Signal;
    for (const auto& [frame, signal] : {std::pair(2500us, Signal::Auto), std::pair(20000us, Signal::Auto),
                                        std::pair(120000us, Signal::Auto), std::pair(120000us, Signal::Voice)})
        for (const auto application : applications) {
            const int channels = frame == 20ms ? 2 : 1;
            auto e = opus::Encoder::create(48000, channels, application);
            assert(e->setDtx(true) && e->setSignal(signal));
            assert(e->setComplexity(frame == 120ms ? 5 : 9)); // DTX of the speech method, and of all
            const auto n = static_cast<std::size_t>(frame * 48 / 1000us);
            Source source(48000, channels);
            auto a = opus::Decoder::create(48000, channels), b = opus::Decoder::create(48000, channels);
            microseconds quiet = 0us;
            for (auto at = 0us; at < 5s; at += frame) {
                source.kind = at < 500ms ? 3 : frame == 120ms ? 4 : 0;
                const auto packet = e->encode(source.get<std::int16_t>(n));
                assert(packet);
                quiet += opus::hasSound(*packet) ? 0us : frame;
                // Decoding such a packet or concealing for that time comes to the same.
                const auto x = a->decode(*packet), y = opus::hasSound(*packet) ? b->decode(*packet) : b->conceal(frame);
                assert(x && y && *x == *y);
            }
            // Below complexity 7 only the speech method hears that nobody speaks through a quiet noise.
            const bool speech = application == opus::Application::Voip ||
                                (application == opus::Application::Audio && signal == Signal::Voice);
            assert(frame == 120ms && !speech ? quiet == 0us : quiet > 3s);
        }
}

static void testMove()
{
    Source source(48000, 2);
    source.kind = 3;
    const auto pcm = source.get<std::int16_t>(960);
    const std::vector<float> floats(1920, std::numeric_limits<float>::quiet_NaN());
    const auto c = cEncoder(48000, 2, opus::Application::Audio);
    const auto cd = cDecoder(48000, 2);
    auto e = opus::orThrow(opus::Encoder::create(48000, 2));
    auto d = opus::orThrow(opus::Decoder::create(48000, 2));
    Bytes p(4000);
    std::vector<std::int16_t> raw(1920);
    const auto same = [&](opus::Encoder& encoder, opus::Decoder& decoder) {
        const int n = opus_encode(c.get(), pcm.data(), 960, p.data(), 4000);
        const auto packet = encoder.encode(pcm);
        assert(packet && *packet == Bytes(p.begin(), p.begin() + n));
        assert(opus_decode(cd.get(), p.data(), n, raw.data(), 960, 0) == 960);
        assert(*decoder.decode(*packet) == raw);
    };
    same(e, d);
    opus::Encoder e2 = std::move(e);
    opus::Decoder d2 = std::move(d);
    same(e2, d2);
    auto& self = e2;
    auto& selfD = d2;
    e2 = std::move(self);
    d2 = std::move(selfD);
    same(e2, d2);

    // Fix 11, with arguments that are wrong as well.
    const auto gone = [](const auto& r) { return failed(r, errc::invalid_state); };
    std::uint8_t out[10];
    assert(gone(e.encode(pcm)) && gone(e.encode(floats)) && gone(e.encodeInto(pcm, out)) && gone(e.setBitrate(1)));
    assert(gone(e.setRate(opus::Rate::Constant)) && gone(e.setComplexity(99)) && gone(e.setFec(true)));
    assert(gone(e.setBandwidth(opus::Bandwidth::Full)) && gone(e.setMaxBandwidth(opus::Bandwidth::Full)));
    assert(gone(e.setSignal(opus::Signal::Music)) && gone(e.setExpectedLoss(-1)) && gone(e.setDtx(true)));
    assert(gone(e.reset()) && e.lookahead() == 0us);
    assert(gone(d.decode(p)) && gone(d.decode(Input())) && gone(d.decodeInto(p, raw)) && gone(d.conceal(20ms)));
    assert(gone(d.conceal(1us)) && gone(d.concealInto(raw)) && gone(d.recover(p, 20ms)));
    assert(gone(d.recoverInto({}, raw)) && gone(d.reset()));

    // A used one again after another is moved into it, and reset(): as new.
    e = std::move(e2);
    d = std::move(d2);
    same(e, d);
    assert(e.reset() && d.reset() && opus_encoder_ctl(c.get(), OPUS_RESET_STATE) == OPUS_OK);
    assert(opus_decoder_ctl(cd.get(), OPUS_RESET_STATE) == OPUS_OK);
    same(e, d);
    auto e3 = opus::Encoder::create(48000, 2);
    assert(e.reset() && *e.encode(pcm) == *e3->encode(pcm));
}

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    testErrors();
    testInput();
    testCreate();
    testEncode(120);
    testStarved(100);
    for (const int channels : {1, 2}) {
        testFrameLength<std::int16_t>(8000, channels);
        testFrameLength<float>(48000, channels);
    }
    testBadFloats();
    testSettingLimits();
    testPackets();
    const int decoded = testDecode();
    testGaps();
    for (const auto application : applications) {
        testTone<std::int16_t>(application, 20ms, 128000);
        testTone<float>(application, 2500us, 256000);
    }
    testTone<float>(opus::Application::Audio, 120ms, 128000);
    testMusicWithFec();
    testRecover();
    testDtx();
    testMove();
    std::printf("%s: %zu packets and %d decoded packets the same as in C; %d times too few bytes for any sound\n",
                opus_get_version_string(), corpus.size(), decoded, mute);
}
