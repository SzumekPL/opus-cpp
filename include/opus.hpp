#pragma once
// C++17/C++23 RAII wrapper for Opus 1.6.1: compresses speech and music into packets and back, std::int16_t or float
// samples. Packets only: a .opus file needs Ogg on top (libopusenc, libogg). Errors carry the OPUS_* code (opus::errc)
// as std::error_code.
// Every number of samples here counts the samples of all channels together, interleaved: 20 ms of stereo at 48000 Hz
// are 1920. Lengths of time are std::chrono durations; samples() converts.

#include <opus.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace opus {

// Everything up to PacketInfo is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// The OPUS_* values: e.code == opus::errc::invalid_packet.
enum class errc {
    bad_arg = OPUS_BAD_ARG,
    buffer_too_small = OPUS_BUFFER_TOO_SMALL,
    internal_error = OPUS_INTERNAL_ERROR,
    invalid_packet = OPUS_INVALID_PACKET,
    unimplemented = OPUS_UNIMPLEMENTED,
    invalid_state = OPUS_INVALID_STATE,
    alloc_fail = OPUS_ALLOC_FAIL,
};

} // namespace opus

template <>
struct std::is_error_code_enum<opus::errc> : std::true_type {};

namespace opus {

// name() "opus", message() is opus_strerror.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "opus"; }
        std::string message(int c) const override { return opus_strerror(c); }
        // So that e.code == std::errc::invalid_argument and std::errc::not_enough_memory hold too.
        std::error_condition default_error_condition(int c) const noexcept override
        {
            switch (c) {
            case OPUS_BAD_ARG: return std::errc::invalid_argument;
            case OPUS_ALLOC_FAIL: return std::errc::not_enough_memory;
            default: return {c, *this};
            }
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == opus::errc::invalid_packet
    std::string message;  // code.message(), or a clearer text for the errors the wrapper itself finds
};

using Bytes = std::vector<std::uint8_t>;

enum class Application {
    Voip = OPUS_APPLICATION_VOIP,                   // calls: speech first
    Audio = OPUS_APPLICATION_AUDIO,                 // music, broadcasts: closest to the input
    LowDelay = OPUS_APPLICATION_RESTRICTED_LOWDELAY // 4 ms less delay, without the methods made for speech
};

enum class Rate {
    Constrained, // variable, but steady enough for a connection of that bitrate; how an encoder starts
    Variable,    // the best quality for the bitrate
    Constant,    // every packet has the same size, but for those of DTX
};

enum class Signal { Auto = OPUS_AUTO, Voice = OPUS_SIGNAL_VOICE, Music = OPUS_SIGNAL_MUSIC };

enum class Bandwidth {
    Auto = OPUS_AUTO,                      // only for Encoder::setBandwidth
    Narrow = OPUS_BANDWIDTH_NARROWBAND,    // sound up to 4 kHz
    Medium = OPUS_BANDWIDTH_MEDIUMBAND,    // 6 kHz
    Wide = OPUS_BANDWIDTH_WIDEBAND,        // 8 kHz
    SuperWide = OPUS_BANDWIDTH_SUPERWIDEBAND, // 12 kHz
    Full = OPUS_BANDWIDTH_FULLBAND,        // 20 kHz
};

// For Encoder::setBitrate, besides a number of bits per second.
inline constexpr int autoBitrate = OPUS_AUTO;       // from the sample rate, channels and frame length; the default
inline constexpr int maxBitrate = OPUS_BITRATE_MAX; // as much as fits in a packet

// No packet of an encoder needs more: 120 ms as 6 frames of 1275 bytes, and 12 bytes of headers.
inline constexpr std::size_t maxPacketSize = 6 * 1275 + 12;

// What a packet says about itself. Only the headers are checked: Opus has no checksum, so a damaged packet may look
// right.
struct PacketInfo {
    int frames;                         // 1..48
    int silentFrames;                   // how many of them hold no sound, see hasSound
    std::chrono::microseconds duration; // of all frames together, 2.5 to 120 ms
    int channels;                       // 1 or 2, as sent: stereo may be sent as mono, and any decoder takes both
    Bandwidth bandwidth;
    bool fec; // also holds a rougher copy of the sound just before it, for Decoder::recover
};

} // namespace opus

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace opus { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace opus { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// A packet to read: a std::vector, std::array or span of std::uint8_t, or a std::string or std::string_view that holds
// the bytes. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Not a char*: it may point to a buffer without a NUL. Say std::string_view(p) or std::string_view(p, n).
    template <class T, std::enable_if_t<!std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view> &&
                                            !std::is_convertible_v<const T&, const char*>, int> = 0>
    Input(const T& text) : Input(std::string_view(text), 0)
    {
    }

    // So that f({ptr, size}) and f({first, last}) work as with a span. An empty range is not handed on:
    // span-lite dereferences its first iterator, which MSVC Debug refuses.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(size == 0 ? Span() : Span(first, size))
    {
    }

    template <class It, class End, std::enable_if_t<!std::is_convertible_v<End, std::size_t> &&
                                                        std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first == last ? Span() : Span(first, last))
    {
    }

    // A literal or a constant array: all of it, except one NUL at the end. So also what follows the text in a
    // const char field[64]: the text alone is std::string_view(field, length).
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N), 0)
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

private:
    Input(std::string_view s, int) : Span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()) {}
};

namespace detail {

inline unexpected<Error> fail(errc e, const char* message = nullptr)
{
    const std::error_code code = e;
    return unexpected<Error>(Error{code, message ? std::string(message) : code.message()});
}
inline Result<void> check(int r)
{
    if (r < 0)
        return fail(static_cast<errc>(r));
    return {};
}
// C does not check its object for NULL (it would crash), so the wrapper does.
inline unexpected<Error> movedFrom() { return fail(errc::invalid_state, "the object was moved from"); }
inline unexpected<Error> badFormat()
{
    return fail(errc::bad_arg, "Opus knows 8000, 12000, 16000, 24000 and 48000 Hz, with 1 or 2 channels");
}

struct Free {
    void operator()(OpusEncoder* e) const noexcept { opus_encoder_destroy(e); }
    void operator()(OpusDecoder* d) const noexcept { opus_decoder_destroy(d); }
};

struct Format {
    int rate, channels;

    std::size_t samples(std::chrono::microseconds t) const noexcept
    {
        return t.count() <= 0 ? 0 : static_cast<std::size_t>(t.count() * rate / 1'000'000 * channels);
    }
    std::size_t longest() const noexcept { return samples(std::chrono::milliseconds(120)); }
};

// The number of frames, or an error. sizes: of each frame, in bytes.
inline int parse(Input packet, opus_int16 (&sizes)[48]) noexcept
{
    if (packet.empty() || packet.size() > INT32_MAX) // C must not get a NULL, and the length would wrap
        return OPUS_INVALID_PACKET;
    return opus_packet_parse(packet.data(), static_cast<opus_int32>(packet.size()), nullptr, nullptr, sizes, nullptr);
}

// The size of the largest frame in the packet, -1 when it is not a packet.
inline int largestFrame(Input packet) noexcept
{
    opus_int16 sizes[48];
    int largest = -1;
    for (int i = parse(packet, sizes) - 1; i >= 0; --i)
        if (sizes[i] > largest)
            largest = sizes[i];
    return largest;
}

} // namespace detail

// False when there is nothing to hear in the packet and it need not be sent: the receiver calls Decoder::conceal for
// that time, or decodes it, which comes to the same. So are most packets of an encoder with setDtx(true) while nobody
// speaks. Now and then, nearly only with setFec(true), one more: the encoder has dropped a frame that did not fit the
// bitrate. In a packet of several frames that may be one of them: PacketInfo::silentFrames.
inline bool hasSound(Input packet) noexcept { return detail::largestFrame(packet) > 1; } // C conceals up to 1 byte

// Errors: invalid_packet (empty, or its headers make no sense).
inline Result<PacketInfo> packetInfo(Input packet)
{
    opus_int16 sizes[48];
    const int frames = detail::parse(packet, sizes);
    if (frames < 0)
        return detail::fail(static_cast<errc>(frames));
    int silent = 0;
    for (int i = 0; i < frames; ++i)
        silent += sizes[i] <= 1;
    const int samples = frames * opus_packet_get_samples_per_frame(packet.data(), 48000);
    return PacketInfo{frames, silent, std::chrono::microseconds(samples / 6 * 125),
                      opus_packet_get_nb_channels(packet.data()),
                      static_cast<Bandwidth>(opus_packet_get_bandwidth(packet.data())),
                      opus_packet_has_lbrr(packet.data(), static_cast<opus_int32>(packet.size())) == 1};
}

// Turns sound into packets, one frame of 2.5, 5, 10, 20, 40, 60, 80, 100 or 120 ms at a time. Owns an OpusEncoder;
// move-only. One object must not be used from two threads at the same time.
// Every packet builds on the ones before it, so one sound (or one call) needs one encoder from start to end, and at the
// other side one decoder. After a move from it every call gives invalid_state.
class Encoder {
public:
    // Rate and channels of the sound it will be given. Other rates, 44100 Hz too, must be converted first.
    // Errors: bad_arg, alloc_fail.
    static Result<Encoder> create(int sampleRate, int channels, Application application = Application::Audio)
    {
        int error = OPUS_OK;
        Encoder e(opus_encoder_create(sampleRate, channels, static_cast<int>(application), &error),
                  {sampleRate, channels});
        if (error == OPUS_BAD_ARG)
            return detail::badFormat();
        if (error != OPUS_OK)
            return detail::fail(static_cast<errc>(error));
        return e;
    }

    // Compresses one frame, samples(20ms) of them for 20 ms. The end of a sound that is not a whole frame must be
    // filled up with silence. The first lookahead() of the decoded sound is not in the input, so add that much silence
    // at the end. float: full scale is -1..1; what is over it may be clipped.
    // Errors: bad_arg (not a legal length; a float over 100 or not a number, where C may send silence instead of the
    // frame), buffer_too_small (the bitrate is too low for any sound at this frame length, where C would send none).
    Result<Bytes> encode(span<const std::int16_t> pcm) { return allocate(pcm); }
    Result<Bytes> encode(span<const float> pcm) { return allocate(pcm); }

    // The same into the caller's memory; gives the size of the packet. A packet never gets larger than out: Opus lowers
    // the quality until it fits, which keeps packets within the limit of a network. maxPacketSize bytes change nothing.
    // Rate::Constant with maxBitrate only adds padding, up to all of out.
    // Errors: as encode(); buffer_too_small also when out has no room for any sound. What is in out is then undefined.
    Result<std::size_t> encodeInto(span<const std::int16_t> pcm, span<std::uint8_t> out)
    {
        return run(opus_encode, pcm, out);
    }
    Result<std::size_t> encodeInto(span<const float> pcm, span<std::uint8_t> out)
    {
        return run(opus_encode_float, pcm, out);
    }

    // Settings; they hold from the next frame on. Errors of all of them: bad_arg, and the old value stays.

    // 500 to 750000 for each channel, or autoBitrate or maxBitrate. Speech is good from about 16000, stereo music from
    // 96000.
    Result<void> setBitrate(int bitsPerSecond)
    {
        if (enc_ && bitsPerSecond != autoBitrate && bitsPerSecond != maxBitrate &&
            (bitsPerSecond < 500 || bitsPerSecond > 750'000 * format_.channels))
            return detail::fail(errc::bad_arg, "the bitrate is not in 500..750000 for each channel"); // C changes it
        return set(OPUS_SET_BITRATE_REQUEST, bitsPerSecond);
    }
    Result<void> setRate(Rate rate)
    {
        const auto constrained = set(OPUS_SET_VBR_CONSTRAINT_REQUEST, rate != Rate::Variable);
        return constrained ? set(OPUS_SET_VBR_REQUEST, rate != Rate::Constant) : constrained;
    }
    // 0 fast .. 10 best; an encoder starts with 9.
    Result<void> setComplexity(int complexity) { return set(OPUS_SET_COMPLEXITY_REQUEST, complexity); }
    // Fixed, whatever the bitrate; Auto is nearly always better.
    Result<void> setBandwidth(Bandwidth b) { return set(OPUS_SET_BANDWIDTH_REQUEST, static_cast<int>(b)); }
    // Auto stays below this one.
    Result<void> setMaxBandwidth(Bandwidth b) { return set(OPUS_SET_MAX_BANDWIDTH_REQUEST, static_cast<int>(b)); }
    // Rarely needed: Auto listens to the sound, from 16000 Hz and complexity 7 on.
    Result<void> setSignal(Signal s) { return set(OPUS_SET_SIGNAL_REQUEST, static_cast<int>(s)); }
    // How many of 100 packets get lost: the more, the better packets stand a loss, at the price of quality.
    Result<void> setExpectedLoss(int percent) { return set(OPUS_SET_PACKET_LOSS_PERC_REQUEST, percent); }
    // Lets a packet hold a rougher copy of the sound before it, for Decoder::recover. Only together with
    // setExpectedLoss: with 0 there is no copy. Only for speech; packetInfo(packet).fec tells.
    // 2 and not 1, with which C puts music through the method made for speech as well, and spoils it.
    Result<void> setFec(bool on) { return set(OPUS_SET_INBAND_FEC_REQUEST, on ? 2 : 0); }
    // Nearly nothing to send while nobody speaks: only packets with hasSound(packet). Below complexity 7 or 16000 Hz
    // it works only while Opus uses the method made for speech: with Application::Voip, Signal::Voice or a low bitrate,
    // in frames of 10 ms or more, never with Application::LowDelay. Otherwise it then needs perfect silence.
    Result<void> setDtx(bool on) { return set(OPUS_SET_DTX_REQUEST, on); }

    // Forgets the sound so far, for another one; the settings stay.
    Result<void> reset() { return set(OPUS_RESET_STATE, 0); }

    // How much later a sound comes out of the decoder: 6.5 ms, 2.5 with Application::LowDelay. 0 after a move from it.
    // Drop decoder.samples(encoder.lookahead()) samples at the start to have it in its old place.
    std::chrono::microseconds lookahead() const noexcept
    {
        opus_int32 perChannel = 0;
        if (enc_)
            opus_encoder_ctl(enc_.get(), OPUS_GET_LOOKAHEAD_REQUEST, &perChannel);
        return std::chrono::microseconds(std::int64_t{perChannel} * 1'000'000 / format_.rate);
    }

    // How many samples that much sound has, all channels together: samples(20ms), samples(2500us).
    std::size_t samples(std::chrono::microseconds duration) const noexcept { return format_.samples(duration); }

private:
    Encoder(OpusEncoder* e, detail::Format format) noexcept : enc_(e), format_(format) {}

    Result<void> set(int request, opus_int32 value)
    {
        if (!enc_)
            return detail::movedFrom();
        return detail::check(opus_encoder_ctl(enc_.get(), request, value));
    }
    opus_int32 get(int request) const noexcept
    {
        opus_int32 value = 0;
        opus_encoder_ctl(enc_.get(), request, &value);
        return value;
    }

    // The rule by which C has just sent only empty frames without looking at the sound (opus_encode_native in Opus
    // 1.6.1). Such a packet looks like DTX, and OPUS_GET_IN_DTX then still gives its answer from before.
    bool tooFewBytes(int frame, int room) const noexcept
    {
        const int perSecond = format_.rate / frame, per6Seconds = 6 * format_.rate / frame; // 60 ms: 16 and 100
        const int wanted = get(OPUS_GET_BITRATE_REQUEST), fits = room * 8 * per6Seconds / 6;
        int bytes = room, bitrate = wanted < fits ? wanted : fits;
        if (!get(OPUS_GET_VBR_REQUEST)) {
            bytes = (bitrate * 6 / per6Seconds + 4) / 8;
            bitrate = bytes * 8 * per6Seconds / 6;
        }
        return bitrate < 24 * perSecond || (perSecond < 50 && (bytes * perSecond < 300 || bitrate < 2400));
    }

    template <class Sample>
    Result<Bytes> allocate(span<const Sample> pcm)
    {
        std::uint8_t packet[maxPacketSize];
        const auto size = encodeInto(pcm, packet);
        if (!size)
            return unexpected<Error>(size.error());
        return Bytes(packet, packet + *size);
    }

    template <class Sample, class Encode>
    Result<std::size_t> run(Encode encode, span<const Sample> pcm, span<std::uint8_t> out)
    {
        if (!enc_)
            return detail::movedFrom();
        const std::size_t channels = static_cast<std::size_t>(format_.channels);
        if (pcm.empty() || pcm.size() > format_.longest() || pcm.size() % channels != 0)
            return badLength();
        if constexpr (std::is_same_v<Sample, float>)
            for (const float s : pcm)
                if (!(std::fabs(s) <= 100.0f)) // also false for NaN
                    return detail::fail(errc::bad_arg, "a float sample is over 100 or NaN; full scale is -1..1");
        if (out.empty())
            return detail::fail(errc::buffer_too_small);
        // No more room than a packet can use: C puts an array of that size on the stack.
        const int room = static_cast<int>(out.size() < maxPacketSize ? out.size() : maxPacketSize);
        const int frame = static_cast<int>(pcm.size() / channels);
        const int r = encode(enc_.get(), pcm.data(), frame, out.data(), room);
        if (r == OPUS_BAD_ARG)
            return badLength();
        if (r < 0)
            return detail::fail(static_cast<errc>(r));
        const std::size_t size = static_cast<std::size_t>(r);
        if (detail::largestFrame(out.first(size)) == 0 && tooFewBytes(frame, room))
            return detail::fail(errc::buffer_too_small, "too few bytes for any sound: raise the bitrate, make the "
                                                        "frame longer or give more room");
        return size;
    }
    static unexpected<Error> badLength()
    {
        return detail::fail(errc::bad_arg,
                            "a frame has 2.5, 5, 10, 20, 40, 60, 80, 100 or 120 ms, see Encoder::samples");
    }

    std::unique_ptr<OpusEncoder, detail::Free> enc_;
    detail::Format format_;
};

// Turns packets back into sound. Owns an OpusDecoder; move-only. One object must not be used from two threads at the
// same time. After a move from it every call gives invalid_state.
// For every packet, in the order they were sent: decode() if it came, conceal() or recover() if it was lost. Sample is
// std::int16_t or float, full scale -1..1.
class Decoder {
public:
    // Rate and channels of the sound it gives, whatever the encoder had. Errors: bad_arg, alloc_fail.
    static Result<Decoder> create(int sampleRate, int channels)
    {
        int error = OPUS_OK;
        Decoder d(opus_decoder_create(sampleRate, channels, &error), {sampleRate, channels});
        if (error == OPUS_BAD_ARG)
            return detail::badFormat();
        if (error != OPUS_OK)
            return detail::fail(static_cast<errc>(error));
        return d;
    }

    // The sound of one packet. Errors: invalid_packet (empty, or its headers make no sense). A packet damaged further
    // in gives noise and no error: Opus has no checksum, the network or container must have one. As float that noise
    // can be a million times over full scale, so limit it before it reaches a loudspeaker; std::int16_t is limited.
    template <class Sample = std::int16_t>
    Result<std::vector<Sample>> decode(Input packet)
    {
        std::vector<Sample> out(sizeOf(packet));
        return whole(out, decodeInto(packet, out));
    }

    // The same into the caller's memory; gives the number of samples. samples(120ms) are enough for any packet.
    // Errors: as decode(); buffer_too_small (nothing was decoded, so the packet can be tried again).
    Result<std::size_t> decodeInto(Input packet, span<std::int16_t> out) { return decodeTo(opus_decode, packet, out); }
    Result<std::size_t> decodeInto(Input packet, span<float> out) { return decodeTo(opus_decode_float, packet, out); }

    // Sound in place of a lost packet: goes on with what was heard last, and fades out when that lasts. Silence before
    // the first packet. duration: how much sound was lost, up to 120 ms in steps of 2.5 ms; the frame length for one
    // packet. Errors: bad_arg (another duration).
    template <class Sample = std::int16_t>
    Result<std::vector<Sample>> conceal(std::chrono::microseconds duration)
    {
        std::vector<Sample> out(sizeOf(duration));
        return whole(out, concealInto(out));
    }

    // The same into the caller's memory; fills all of out.
    Result<void> concealInto(span<std::int16_t> out) { return fill(opus_decode, Input(), out); }
    Result<void> concealInto(span<float> out) { return fill(opus_decode_float, Input(), out); }

    // Better than conceal() for a lost packet when the one right after it is here: takes the copy the encoder put there
    // (Encoder::setFec). Decode `next` itself after that. duration: as for conceal(); of a longer gap the copy covers
    // the end. What `next` has no copy of is concealed: packetInfo(next).fec tells. So is a gap shorter than its frame,
    // and one that comes right after music.
    // Errors: bad_arg (another duration), invalid_packet.
    template <class Sample = std::int16_t>
    Result<std::vector<Sample>> recover(Input next, std::chrono::microseconds duration)
    {
        std::vector<Sample> out(sizeOf(duration));
        return whole(out, recoverInto(next, out));
    }

    // The same into the caller's memory; fills all of out.
    Result<void> recoverInto(Input next, span<std::int16_t> out) { return recoverTo(opus_decode, next, out); }
    Result<void> recoverInto(Input next, span<float> out) { return recoverTo(opus_decode_float, next, out); }

    // Forgets the sound so far, for another one.
    Result<void> reset()
    {
        if (!dec_)
            return detail::movedFrom();
        return detail::check(opus_decoder_ctl(dec_.get(), OPUS_RESET_STATE));
    }

    // How many samples that much sound has, all channels together: samples(20ms), samples(2500us).
    std::size_t samples(std::chrono::microseconds duration) const noexcept { return format_.samples(duration); }

private:
    Decoder(OpusDecoder* d, detail::Format format) noexcept : dec_(d), format_(format) {}

    // 0 for what the calls below refuse.
    std::size_t sizeOf(Input packet) const noexcept
    {
        opus_int16 sizes[48];
        const int frames = detail::parse(packet, sizes);
        return frames <= 0 ? 0
                           : static_cast<std::size_t>(frames * format_.channels *
                                                      opus_packet_get_samples_per_frame(packet.data(), format_.rate));
    }
    std::size_t sizeOf(std::chrono::microseconds duration) const noexcept
    {
        const bool good = duration <= std::chrono::milliseconds(120) && duration.count() % 2500 == 0;
        return good ? samples(duration) : 0;
    }

    template <class Sample, class T>
    static Result<std::vector<Sample>> whole(std::vector<Sample>& out, const Result<T>& done)
    {
        if (!done)
            return unexpected<Error>(done.error());
        return std::move(out);
    }

    template <class Sample, class Decode>
    Result<std::size_t> decodeTo(Decode decode, Input packet, span<Sample> out)
    {
        if (!dec_)
            return detail::movedFrom();
        const std::size_t size = sizeOf(packet);
        if (size == 0)
            return detail::fail(errc::invalid_packet);
        if (out.size() < size)
            return detail::fail(errc::buffer_too_small);
        const auto done = call(decode, packet, out.first(size), 0);
        if (!done)
            return unexpected<Error>(done.error());
        return size;
    }

    template <class Sample, class Decode>
    Result<void> recoverTo(Decode decode, Input next, span<Sample> out)
    {
        if (dec_ && sizeOf(next) == 0) // C would conceal for an empty one
            return detail::fail(errc::invalid_packet);
        return fill(decode, next, out);
    }

    // An empty packet: conceal.
    template <class Sample, class Decode>
    Result<void> fill(Decode decode, Input packet, span<Sample> out)
    {
        if (!dec_)
            return detail::movedFrom();
        // Not over 120 ms: C puts an array of that size on the stack.
        if (out.empty() || out.size() > format_.longest() || out.size() % samples(std::chrono::microseconds(2500)) != 0)
            return detail::fail(errc::bad_arg, "a gap has 2.5 to 120 ms in steps of 2.5 ms, see Decoder::samples");
        return call(decode, packet, out, packet.empty() ? 0 : 1);
    }

    template <class Sample, class Decode>
    Result<void> call(Decode decode, Input packet, span<Sample> out, int fec)
    {
        return detail::check(decode(dec_.get(), packet.empty() ? nullptr : packet.data(),
                                    static_cast<opus_int32>(packet.size()), out.data(),
                                    static_cast<int>(out.size()) / format_.channels, fec));
    }

    std::unique_ptr<OpusDecoder, detail::Free> dec_;
    detail::Format format_;
};

}} // namespace opus::cxx23 or opus::cxx17
