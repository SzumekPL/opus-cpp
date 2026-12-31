<p align="center">
  <img width="485" src="docs/logo.svg" alt="opus-cpp: speech and music for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-8b5cf6?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/Opus-1.6.1-f43f5e?style=flat-square" alt="Opus 1.6.1">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 22 lines in C, 4 with opus-cpp">

**The Opus you know, without the pain of C.**

A small C++17/C++23 wrapper for [Opus](https://github.com/xiph/opus) 1.6.1 (libopus), the C library that compresses speech and music.

- **Easy:** samples in a `std::vector`, times as `20ms`.
- **Safe:** the encoder and the decoder free themselves, and a wrong number of samples is an error.
- **Clear:** errors are values (`std::expected`), or exceptions with `opus::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(opus-cpp)
target_link_libraries(my_app PRIVATE opus_cpp::opus_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(opus_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE opus_cpp::opus_cpp)
```

The header of the wrapper is `opus.hpp`, and the C header is `opus.h`. The install puts `opus.h`, the library and the two C++17 headers in `opus_cpp` subfolders, so it does not overwrite the files of a system Opus.

</details>

### Step 2. Use it

**The wrapper does not write or read `.opus` files.** Opus gives only packets. An `.opus` file is packets in an Ogg container, and for this you need a second library: [libopusenc](https://github.com/xiph/libopusenc) (writing), [opusfile](https://github.com/xiph/opusfile) (reading) or [libogg](https://github.com/xiph/ogg) alone.

```cpp
#include <opus.hpp>
#include <cmath>
#include <iostream>
#include <vector>

int main()
{
    using namespace std::chrono_literals;
    auto encoder = opus::Encoder::create(48000, 2); // 48000 Hz, stereo
    auto decoder = opus::Decoder::create(48000, 2);
    if (!encoder || !decoder)
        return 1;

    std::vector<float> pcm(encoder->samples(20ms)); // one frame: 1920 samples, left and right in turns
    for (std::size_t i = 0; i < pcm.size(); ++i)
        pcm[i] = 0.3f * std::sin(0.0576f * static_cast<float>(i / 2)); // 440 Hz

    auto packet = encoder->encode(pcm); // std::vector<std::uint8_t> exactly as long as the packet
    if (!packet) {
        std::cerr << "encode: " << packet.error().message << '\n';
        return 1;
    }
    auto sound = decoder->decode<float>(*packet); // the packet gives the length
    if (!sound) {
        std::cerr << "decode: " << sound.error().message << '\n';
        return 1;
    }
    std::cout << pcm.size() * sizeof(float) << " -> " << packet->size() << " bytes\n";
}
```

A call over a network, here with exceptions. The sender adds a copy of the previous frame to the packets (FEC) and sends nothing when nobody speaks (DTX):

```cpp
opus::Encoder caller()
{
    using opus::orThrow;
    auto e = orThrow(opus::Encoder::create(16000, 1, opus::Application::Voip));
    orThrow(e.setBitrate(24000));
    orThrow(e.setExpectedLoss(10)); // percent of packets; without this there is no copy
    orThrow(e.setFec(true));
    orThrow(e.setDtx(true));
    return e;
}

template <class Send>
void speak(opus::Encoder& e, const std::vector<std::int16_t>& frame, Send send)
{
    const opus::Bytes packet = opus::orThrow(e.encode(frame));
    if (opus::hasSound(packet))
        send(packet);
}
```

The receiver, when a packet with a 20 ms frame got lost:

```cpp
using namespace std::chrono_literals;

// The next packet is already here: the lost frame from the copy that it carries. After this decode `next` itself too.
std::vector<std::int16_t> fromCopy(opus::Decoder& d, const opus::Bytes& next)
{
    return opus::orThrow(d.recover(next, 20ms));
}

// Nothing to wait for: a sound guessed from what was heard before.
std::vector<std::int16_t> guessed(opus::Decoder& d)
{
    return opus::orThrow(d.conceal(20ms));
}
```

## 📖 API

Everything is in the namespace `opus`. `Result<T>` is `std::expected<T, opus::Error>`, and `Bytes` is `std::vector<std::uint8_t>`. **The number of samples always covers all channels**, and you give time as `std::chrono` (`20ms`, `2500us`); `samples(time)` of the encoder and the decoder converts one to the other. The sample rate is 8000, 12000, 16000, 24000 or 48000 Hz, with 1 or 2 channels. Sound at 44100 Hz must first be converted with another library.

| Encoder: `opus::Encoder` | What it does |
|---|---|
| `create(rate, channels, application = Audio)` | `Application::Voip` (calls), `Audio` (music) or `LowDelay` (the delay is 4 ms smaller) |
| `encode(pcm)` | one frame to one packet; a frame has 2.5, 5, 10, 20, 40, 60, 80, 100 or 120 ms |
| `encodeInto(pcm, out)` | the same into the given memory, returns the size. A packet is never bigger than `out`: Opus lowers the quality until it fits. Space for `opus::maxPacketSize` bytes lowers nothing |
| `setBitrate(bps)` | 500 to 750000 for each channel, `autoBitrate` (it starts like this) or `maxBitrate` |
| `setRate(rate)` | `Rate::Constrained` (it starts like this), `Variable` or `Constant` |
| `setComplexity(0..10)` | fast or exact |
| `setFec(on)`, `setExpectedLoss(percent)` | a copy of the previous frame in the packet, only for speech and only with both settings |
| `setDtx(on)` | almost nothing to send when nobody speaks. Below 16000 Hz or complexity 7 it works only when Opus uses the method for speech: with `Voip`, `Signal::Voice` or a low bitrate, in frames from 10 ms, never with `LowDelay`; if not, it needs complete silence then |
| `setBandwidth(b)`, `setMaxBandwidth(b)`, `setSignal(s)` | usually not needed: Opus chooses the bandwidth itself, and from 16000 Hz and complexity 7 it recognizes speech |
| `lookahead()` | the delay: 6.5 ms, with `LowDelay` 2.5 ms |
| `reset()` | forgets the sound so far, the settings stay |

| Decoder: `opus::Decoder` | What it does |
|---|---|
| `create(rate, channels)` | what samples it should give; it does not have to be the same as in the encoder |
| `decode<Sample>(packet)` | `std::int16_t` (default) or `float` |
| `conceal<Sample>(duration)` | a sound in place of a lost packet, up to 120 ms; before the first packet silence |
| `recover<Sample>(next, duration)` | the same from the copy in the next packet, and when there is none, or music was just playing, like `conceal` |
| `decodeInto`, `concealInto`, `recoverInto` | the same into the given memory; `samples(120ms)` is enough for every packet |
| `reset()` | forgets the sound so far |

| Packet | What it does |
|---|---|
| `opus::packetInfo(packet)` | `frames`, `silentFrames` (how many of them have no sound), `duration`, `channels`, `bandwidth`, `fec` (does it have a copy for `recover`) |
| `opus::hasSound(packet)` | `false` when there is nothing to hear in it and you do not need to send it |

<details>
<summary><b>Good to know: order of packets, delay, threads</b></summary>
<br>

- One sound is one encoder and one decoder from the start to the end: each packet is based on the previous ones.
- The start of a decoded sound is `lookahead()` of silence. To put the sound in its place, drop `decoder.samples(encoder.lookahead())` samples, and at the end encode the same amount of silence.
- You can give a packet as a `std::vector`, `std::array` or `span` of bytes, or as a `std::string`, without a cast.
- You can only move the objects. Do not use one object from two threads at the same time.

</details>

## 🚨 Errors

`Error` has a `code` (`std::error_code`) and a `message`.

| `opus::errc` | When |
|---|---|
| `bad_arg` | a wrong sample rate or number of channels; a number of samples that is not a frame; a `float` sample over 100 or NaN; a setting out of range; `conceal` and `recover` for a time other than 2.5 to 120 ms in steps of 2.5 ms |
| `buffer_too_small` | a bitrate (or `out`) too small for any sound at this frame length; not enough space in `decodeInto`, then nothing is decoded |
| `invalid_packet` | an empty packet or a header that makes no sense |
| `invalid_state` | an object after a move |
| `alloc_fail` | no memory for the object |
| `internal_error`, `unimplemented` | C codes to make it complete |

`bad_arg` is also equal to `std::errc::invalid_argument`, and `alloc_fail` to `std::errc::not_enough_memory`.

**A damaged packet usually gives no error, only noise.** Opus has no checksum and checks only the headers; the network or the container must have a checksum. As `float` such noise can be a million times louder than the full scale (−1..1), so limit it before the speaker. `std::int16_t` is always limited.

## 🔍 Differences from the C API

Packets, samples and error codes are the same as in C. The test compares them with the raw API, mostly on bad data. The differences are there on purpose:

<details>
<summary><b>Show all 11 differences</b></summary>
<br>

1. A `float` sample over 100, infinite or NaN is an error. C can then encode silence in place of the frame and say nothing, for example when somebody gives `float` in the scale of 16-bit samples (±32767 and not ±1).
2. A too small bitrate is an error. With frames of 2.5 ms and less than 9600 b/s C gives only empty packets and says nothing; at 20 ms the limit is 1200 b/s (with `Rate::Constant` 8000 and 1000 b/s).
3. `encodeInto` gives C at most `maxPacketSize` of space. C reserves as much on the stack as the buffer has: on Windows a buffer of about 1 MB ends the program. The packet is the same; the exception is the padding with `Rate::Constant` and `maxBitrate`.
4. `encodeInto` without any space is `buffer_too_small`, and `decodeInto` with too little space is always the same error.
5. A bitrate out of range is an error. C takes the nearest allowed one.
6. A number of samples that cannot be divided by the number of channels is an error. In C you cannot notice this.
7. An empty packet is an error. For C an empty packet means "lost"; here you have `conceal` for this.
8. `conceal` and `recover` over 120 ms are an error. C reserves as much on the stack as there is sound: on Windows a few seconds end the program.
9. A packet over 2 GiB is an error. In C its length would wrap around.
10. An object after a move gives an error. C crashes on `NULL`.
11. `setFec(true)` is the value 2 in C, not 1. With the value 1 C also encodes music with the method for speech and damages it a lot.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads Opus (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the static library: with `OPUS_HARDENING`, without tests, programs, DRED and OSCE. This part downloads nothing more. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer Opus release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow). It sees only tags with three numbers (`v1.6.2`): it does not notice releases like `v1.6` or `v1.7`.

</details>

## 🚧 Limits

- At most two channels: no surround sound (multistream, ambisonics).
- Not supported: joining and splitting packets (repacketizer), 24-bit samples (`float` has the same precision), your own modes, 96 kHz and the extras with neural networks (DRED, OSCE, deep loss concealment).
- The encoder sometimes drops a frame that does not fit in the bitrate, almost only with FEC (in a try on artificial sounds less than 1 in 1000). This is not an error: `packetInfo` counts it in `silentFrames`, and the decoder hides the gap.
- `float` over ±1 can already be cut while encoding.
- The result is a normal `std::vector`: when there is no memory for it, it throws `std::bad_alloc`.

## 📄 License

Opus uses a BSD license (file `COPYING` in its source) and is linked statically here: a program that contains it must include this license. The patents for Opus are available without fees, links to the conditions are in the same file. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
