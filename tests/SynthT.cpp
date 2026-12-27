// SPDX-License-Identifier: BSD-2-Clause

// This code is part of the sfizz library and is licensed under a BSD 2-clause
// license. You should have receive a LICENSE.md file along with the code.
// If not, contact the sfizz maintainers at https://github.com/sfztools/sfizz

#include "sfizz/Synth.h"
#include "sfizz/Region.h"
#include "sfizz/Layer.h"
#include "sfizz/SisterVoiceRing.h"
#include "sfizz/FilePool.h"
#include "sfizz/SfzHelpers.h"
#include "sfizz/utility/NumericId.h"
#include "BitArray.h"
#include "TestHelpers.h"
#include "catch2/catch.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <random>
#include <thread>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
using namespace Catch::literals;
using namespace sfz::literals;

// Need these for the introspection of Synth
#include "sfizz/Effects.h"

TEST_CASE("[Synth] Play and check active voices")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzFile(fs::current_path() / "tests/TestFiles/groups_avl.sfz");

    synth.noteOn(0, 36, 24);
    synth.noteOn(0, 36, 89);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 2);
    // Render for a while
    for (int i = 0; i < 300; ++i)
        synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 0);
}

TEST_CASE("[Synth] All sound off")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzFile(fs::current_path() / "tests/TestFiles/groups_avl.sfz");
    synth.noteOn(0, 36, 24);
    synth.noteOn(0, 36, 89);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 2);
    synth.allSoundOff();
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 0);
}

TEST_CASE("[Synth] No key is held after all sound off")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/held_keys.sfz", R"(
        <region> key=60 trigger=first sample=*sine
        <region> key=60 trigger=legato sample=*saw
        <region> key=62 sw_down=24 sample=*triangle
        <region> key=62 sw_up=24 sample=*square
    )");
    const auto play = [&] {
        synth.noteOn(0, 60, 100);
        synth.noteOn(0, 62, 100);
    };

    synth.noteOn(0, 24, 100);
    play();
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw", "*triangle" } );

    synth.allSoundOff();
    REQUIRE( playingSamples(synth).empty() );
    play();
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*square" } );
}

TEST_CASE("[Synth] Sequences, previous notes and timers start over after all sound off")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/start_over.sfz", R"(
        <region> key=60 seq_length=2 seq_position=1 sample=*sine
        <region> key=60 seq_length=2 seq_position=2 sample=*saw
        <region> key=60 sw_previous=60 sample=*triangle
        <region> key=62 group=1 lotimer=10 sample=*square
        <region> key=62 group=1 hitimer=10 sample=*noise
    )");
    const auto play = [&] {
        for (int key : { 60, 60, 62, 62 })
            synth.noteOn(0, key, 100);
        return playingSamples(synth);
    };

    const std::vector<std::string> expected { "*sine", "*saw", "*triangle", "*square", "*noise", "*noise" };
    REQUIRE( play() == expected );
    synth.allSoundOff();
    synth.noteOn(0, 60, 100);
    synth.allSoundOff();
    REQUIRE( play() == expected );
}

TEST_CASE("[Synth] No release waits for the pedal after all sound off")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/pedal_release.sfz", R"(
        <region> key=60 trigger=release rt_dead=on sample=*sine
    )");
    const auto pedal = GENERATE(64, 66);
    const auto playWithPedal = [&] {
        synth.noteOn(0, 60, 100);
        synth.cc(0, pedal, 127);
        synth.noteOff(0, 60, 100);
    };

    playWithPedal();
    synth.cc(0, pedal, 0);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );

    synth.allSoundOff();
    playWithPedal();
    synth.allSoundOff();
    synth.cc(0, pedal, 0);
    REQUIRE( playingSamples(synth).empty() );
}

TEST_CASE("[Synth] All sound off keeps the keyswitch and the controllers")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/kept.sfz", R"(
        <global> sw_lokey=24 sw_hikey=26 sw_default=24 key=60
        <region> sw_last=24 sample=*sine
        <region> sw_last=25 sample=*saw
        <region> sw_lolast=25 sw_hilast=26 locc20=64 sample=*triangle
    )");
    synth.noteOn(0, 25, 100);
    synth.noteOff(0, 25, 100);
    synth.cc(0, 20, 100);
    synth.allSoundOff();
    synth.noteOn(0, 60, 100);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw", "*triangle" } );
}

// The first block of a note after all sound off, in a synth that has played before it or in a new one
static std::vector<float> playAfterAllSoundOff(const std::string& sfz, bool playedBefore)
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/at_rest.sfz", sfz);
    if (playedBefore) {
        for (int cc : { 7, 10, 11, 20 })
            synth.cc(0, cc, 90);
        synth.noteOn(0, 60, 127);
        synth.renderBlock(buffer);
    }

    synth.allSoundOff();
    synth.cc(0, 121, 0);
    synth.noteOn(0, 60, 127);
    synth.renderBlock(buffer);
    std::vector<float> output;
    for (size_t channel : { 0, 1 })
        absl::c_copy(buffer.getConstSpan(channel), std::back_inserter(output));
    return output;
}

TEST_CASE("[Synth] No controller glides to its value after all sound off")
{
    const std::string sfz = R"(
        <control> set_cc20=127
        <region> key=60 sample=*sine amplitude_oncc20=100 amplitude_smoothcc20=100
    )";
    REQUIRE( approxEqual<float>(playAfterAllSoundOff(sfz, true), playAfterAllSoundOff(sfz, false), 1e-6f) );
}

TEST_CASE("[Synth] No effect goes on from the notes before all sound off")
{
    const std::string effect = GENERATE(
        "filter filter_cutoff=900 filter_resonance=8", "eq eq_freq=700 eq_gain=9", "apan apan_depth=90 apan_wet=100",
        "lofi bitred=60 decim=40", "limiter", "comp comp_threshold=-30 comp_ratio=6", "gate gate_threshold=-30",
        "disto disto_depth=60 disto_wet=100", "strings strings_number=40 strings_wet=80",
        "fverb reverb_type=large_hall reverb_wet=60", "rectify rectify=60");
    CAPTURE( effect );
    const std::string sfz = R"(
        <region> key=60 sample=*saw effect1=80
        <effect> directtomain=100 fx1tomain=100
        <effect> bus=fx1 type=)" + effect;
    REQUIRE( approxEqual<float>(playAfterAllSoundOff(sfz, true), playAfterAllSoundOff(sfz, false), 1e-6f) );
}

TEST_CASE("[Synth] Change the number of voice while playing")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzFile(fs::current_path() / "tests/TestFiles/groups_avl.sfz");

    synth.noteOn(0, 36, 24);
    synth.noteOn(0, 36, 89);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 2);
    synth.setNumVoices(8);
    REQUIRE(synth.getNumActiveVoices() == 0);
    REQUIRE(synth.getNumVoices() == 8);
}

TEST_CASE("[Synth] Check that the sample per block and sample rate are actually propagated to all voices even on recreation")
{
    sfz::Synth synth;
    synth.setSamplesPerBlock(256);
    synth.setSampleRate(96000);
    for (int i = 0; i < synth.getNumVoices(); ++i)
    {
        REQUIRE( synth.getVoiceView(i)->getSamplesPerBlock() == 256 );
        REQUIRE( synth.getVoiceView(i)->getSampleRate() == 96000.0f );
    }
    synth.setNumVoices(8);
    for (int i = 0; i < synth.getNumVoices(); ++i)
    {
        REQUIRE( synth.getVoiceView(i)->getSamplesPerBlock() == 256 );
        REQUIRE( synth.getVoiceView(i)->getSampleRate() == 96000.0f );
    }
    synth.setSamplesPerBlock(128);
    synth.setSampleRate(48000);
    for (int i = 0; i < synth.getNumVoices(); ++i)
    {
        REQUIRE( synth.getVoiceView(i)->getSamplesPerBlock() == 128 );
        REQUIRE( synth.getVoiceView(i)->getSampleRate() == 48000.0f );
    }
    synth.setNumVoices(64);
    for (int i = 0; i < synth.getNumVoices(); ++i)
    {
        REQUIRE( synth.getVoiceView(i)->getSamplesPerBlock() == 128 );
        REQUIRE( synth.getVoiceView(i)->getSampleRate() == 48000.0f );
    }
}

TEST_CASE("[Synth] Check that we can change the size of the preload before and after loading")
{
    sfz::Synth synth;
    synth.setPreloadSize(512);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzFile(fs::current_path() / "tests/TestFiles/groups_avl.sfz");
    synth.setPreloadSize(1024);

    synth.noteOn(0, 36, 24);
    synth.noteOn(0, 36, 89);
    synth.renderBlock(buffer);
    synth.setPreloadSize(2048);
    synth.renderBlock(buffer);
}

TEST_CASE("[Synth] All notes offs/all sounds off")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.setNumVoices(8);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sound_off.sfz", R"(
        <region> key=60 sample=*noise
        <region> key=62 sample=*noise
    )");
    synth.noteOn(0, 60, 63);
    synth.noteOn(0, 62, 63);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
    synth.cc(0, 120, 63);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    synth.noteOn(0, 62, 63);
    synth.noteOn(0, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
    synth.cc(0, 123, 63);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
}

TEST_CASE("[Synth] All notes off and all sound off release the keyswitches which are held")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/held_keyswitches.sfz", R"(
        <global> sw_lokey=30 sw_hikey=31 sw_default=30 key=60
        <region> sw_down=24 sample=*sine
        <region> sw_up=24 sample=*saw
        <region> sw_last=31 sample=*triangle
    )");
    synth.noteOn(0, 31, 100);
    synth.noteOn(0, 24, 100);
    synth.noteOn(0, 60, 100);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*triangle" } );

    const auto cc = GENERATE(120, 123);
    synth.cc(0, cc, 0);
    REQUIRE( playingSamples(synth).empty() );
    synth.noteOn(0, 60, 100);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw", "*triangle" } );
}

TEST_CASE("[Synth] Reset all controllers")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    const sfz::MidiState& midiState = synth.getResources().getMidiState();
    synth.cc(0, 12, 64);
    synth.renderBlock(buffer);
    REQUIRE(midiState.getCCValue(12) == 64_norm);
    synth.cc(0, 121, 64);
    synth.renderBlock(buffer);
    REQUIRE(midiState.getCCValue(12) == 0_norm);
}

TEST_CASE("[Synth] Releasing before the EG started smoothing (initial delay) kills the voice")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.setNumVoices(1);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/delay_release.sfz", R"(
        <region> ampeg_delay=0.005 ampeg_release=1 sample=*noise
    )");
    synth.noteOn(0, 60, 63);
    synth.noteOff(100, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( synth.getVoiceView(0)->isFree() );
    synth.noteOn(200, 60, 63);
    synth.noteOff(1000, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( !synth.getVoiceView(0)->isFree() );
}

TEST_CASE("[Synth] Releasing after the initial and normal mode does not trigger a fast release")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer{ 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.setNumVoices(1);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/delay_release.sfz", R"(
        <region> ampeg_delay=0.005 ampeg_release=1 sample=*noise
    )");
    synth.noteOn(200, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( !synth.getVoiceView(0)->isFree() );
    synth.noteOff(0, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( !synth.getVoiceView(0)->isFree() );
}

TEST_CASE("[Synth] Trigger=release and an envelope properly kills the voice at the end of the envelope")
{
    sfz::Synth synth;
    synth.setSampleRate(48000);
    synth.setSamplesPerBlock(480);
    sfz::AudioBuffer<float> buffer(2, 480);
    synth.setNumVoices(1);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/envelope_trigger_release.sfz", R"(
        <group> lovel=0 hivel=127
        <region> sample=*silence
        <region> trigger=release sample=*noise loop_mode=one_shot
                 ampeg_attack=0.02 ampeg_decay=0.02 ampeg_release=0.1 ampeg_sustain=0
    )");
    synth.noteOn(0, 60, 63);
    synth.noteOff(10, 60, 63);
    synth.renderBlock(buffer); // Attack (0.02)
    REQUIRE( !synth.getVoiceView(0)->isFree() );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Decay (0.02)
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Release (0.1)
    REQUIRE(synth.getVoiceView(0)->offedOrFree());
    // Release is 0.1s
    for (int i = 0; i < 10; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getVoiceView(0)->isFree() );
}

TEST_CASE("[Synth] Trigger=release_key and an envelope properly kills the voice at the end of the envelope")
{
    sfz::Synth synth;
    synth.setSampleRate(48000);
    synth.setSamplesPerBlock(480);
    sfz::AudioBuffer<float> buffer(2, 480);
    synth.setNumVoices(1);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/envelope_trigger_release_key.sfz", R"(
        <group> lovel=0 hivel=127
        <region> trigger=release_key sample=*noise loop_mode=one_shot
                 ampeg_attack=0.02 ampeg_decay=0.02 ampeg_release=0.1 ampeg_sustain=0
    )");
    synth.noteOn(0, 60, 63);
    synth.noteOff(10, 60, 63);
    synth.renderBlock(buffer); // Attack (0.02)
    REQUIRE( !synth.getVoiceView(0)->isFree() );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Decay (0.02)
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Release (0.1)
    REQUIRE(synth.getVoiceView(0)->released());
    // Release is 0.1s
    for (int i = 0; i < 10; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getVoiceView(0)->isFree() );
}

TEST_CASE("[Synth] loopmode=one_shot and an envelope properly kills the voice at the end of the envelope")
{
    sfz::Synth synth;
    synth.setSampleRate(48000);
    synth.setSamplesPerBlock(480);
    sfz::AudioBuffer<float> buffer(2, 480);
    synth.setNumVoices(1);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/envelope_one_shot.sfz", R"(
        <group> lovel=0 hivel=127
        <region> sample=*noise loop_mode=one_shot
                 ampeg_attack=0.02 ampeg_decay=0.02 ampeg_release=0.1 ampeg_sustain=0
    )");
    synth.noteOn(0, 60, 63);
    synth.noteOff(0, 60, 63);
    synth.renderBlock(buffer); // Attack (0.02)
    REQUIRE( !synth.getVoiceView(0)->isFree() );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Decay (0.02)
    synth.renderBlock(buffer);
    synth.renderBlock(buffer); // Release (0.1)
    REQUIRE(synth.getVoiceView(0)->released());
    // Release is 0.1s
    for (int i = 0; i < 10; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getVoiceView(0)->isFree() );
}

TEST_CASE("[Synth] Number of effect buses and resetting behavior")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/base.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine
    )");
    REQUIRE( synth.getEffectBusView(0) != nullptr); // We have a main bus
    // Check that we can render blocks
    for (int i = 0; i < 100; ++i)
        synth.renderBlock(buffer);

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_2.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <effect> directtomain=50 fx1tomain=50 type=lofi bus=fx1 bitred=90 decim=10
    )");
    REQUIRE( synth.getEffectBusView(0) != nullptr); // We have a main bus
    REQUIRE( synth.getEffectBusView(1) != nullptr); // and an FX bus
    // Check that we can render blocks
    for (int i = 0; i < 100; ++i)
        synth.renderBlock(buffer);

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/base.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine
    )");
    REQUIRE( synth.getEffectBusView(0) != nullptr); // We have a main bus
    REQUIRE( synth.getEffectBusView(1) == nullptr); // and no FX bus
    // Check that we can render blocks
    for (int i = 0; i < 100; ++i)
        synth.renderBlock(buffer);

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_3.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <effect> directtomain=50 fx3tomain=50 type=lofi bus=fx3 bitred=90 decim=10
    )");
    REQUIRE( synth.getEffectBusView(0) != nullptr); // We have a main bus
    REQUIRE( synth.getEffectBusView(1) == nullptr); // empty/uninitialized fx bus
    REQUIRE( synth.getEffectBusView(2) == nullptr); // empty/uninitialized fx bus
    REQUIRE( synth.getEffectBusView(3) != nullptr); // and an FX bus (because we built up to fx3)
    REQUIRE( synth.getEffectBusView(3)->numEffects() == 1);
    // Check that we can render blocks
    for (int i = 0; i < 100; ++i)
        synth.renderBlock(buffer);
}

TEST_CASE("[Synth] No effect in the main bus")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/base.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr); // We have a main bus
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 1 );
    REQUIRE( bus->gainToMix() == 0 );
}

TEST_CASE("[Synth] One effect")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_1.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine
        <effect> type=lofi bitred=90 decim=10
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr); // We have a main bus
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 1 );
    REQUIRE( bus->gainToMix() == 0 );
}

TEST_CASE("[Synth] Effect on a second bus")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_2.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <effect> directtomain=50 fx1tomain=50 type=lofi bus=fx1 bitred=90 decim=10
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr); // We have a main bus
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
}


TEST_CASE("[Synth] Effect on a third bus")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_3.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <effect> directtomain=50 fx3tomain=50 type=lofi bus=fx3 bitred=90 decim=10
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr); // We have a main bus
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(3);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
}

TEST_CASE("[Synth] Gain to mix")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/to_mix.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <effect> fx1tomix=50 bus=fx1 type=lofi bitred=90 decim=10
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr); // We have a main bus
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 1 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 0 );
    REQUIRE( bus->gainToMix() == 0.5 );
}

TEST_CASE("[Synth] Effect with two outputs")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_2.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <region> lokey=0 hikey=127 sample=*sine effect1=100 output=1
        <effect> directtomain=50 fx1tomain=50 type=lofi bus=fx1 bitred=90 decim=10
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(0, 1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 1 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1, 1);
    REQUIRE( bus == nullptr);
}

TEST_CASE("[Synth] Effect on the second output, with two outputs")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/Effects/bitcrusher_2.sfz", R"(
        <region> lokey=0 hikey=127 sample=*sine effect1=100
        <region> lokey=0 hikey=127 sample=*sine effect1=100 output=1
        <effect> directtomain=50 fx1tomain=50 type=lofi bus=fx1 bitred=90 decim=10 output=1
    )");
    auto bus = synth.getEffectBusView(0);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 1 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1);
    REQUIRE( bus == nullptr);
    bus = synth.getEffectBusView(0, 1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 0 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
    bus = synth.getEffectBusView(1, 1);
    REQUIRE( bus != nullptr);
    REQUIRE( bus->numEffects() == 1 );
    REQUIRE( bus->gainToMain() == 0.5 );
    REQUIRE( bus->gainToMix() == 0 );
}

TEST_CASE("[Synth] Basic curves")
{
    sfz::Synth synth;
    const sfz::CurveSet& curves = synth.getResources().getCurves();
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/curves.sfz", R"(
        <region> sample=*sine
        <curve>curve_index=18 v000=0 v095=0.5 v127=1
        <curve>curve_index=17 v000=0 v095=0.5 v100=1
    )");
    REQUIRE( synth.getNumCurves() == 19 );
    REQUIRE( curves.getCurve(18).evalCC7(127) == 1.0f );
    REQUIRE( curves.getCurve(18).evalCC7(95) == 0.5f );
    REQUIRE( curves.getCurve(17).evalCC7(100) == 1.0f );
    REQUIRE( curves.getCurve(17).evalCC7(95) == 0.5f );
    // Default linear
    REQUIRE( curves.getCurve(16).evalCC7(63) == Approx(63_norm) );
}

TEST_CASE("[Synth] Velocity points")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/velocity_endpoints.sfz", R"(
        <region> amp_velcurve_064=1 sample=*sine
        <region> amp_velcurve_064=1 amp_veltrack=-100 sample=*sine
    )");
    REQUIRE( !synth.getRegionView(0)->velocityPoints.empty());
    REQUIRE( synth.getRegionView(0)->velocityPoints[0].first == 64 );
    REQUIRE( synth.getRegionView(0)->velocityPoints[0].second == 1.0_a );
    REQUIRE( !synth.getRegionView(1)->velocityPoints.empty());
    REQUIRE( synth.getRegionView(1)->velocityPoints[0].first == 64 );
    REQUIRE( synth.getRegionView(1)->velocityPoints[0].second == 1.0_a );
}

TEST_CASE("[Synth] Region by identifier")
{
    sfz::Synth synth;
    synth.loadSfzString("regionByIdentifier.sfz", R"(
        <region>sample=*sine
        <region>sample=*sine
        <region>sample=doesNotExist.wav
        <region>sample=*sine
        <region>sample=doesNotExist.wav
        <region>sample=*sine
    )");

    REQUIRE(synth.getNumRegions() == 6);
    for (int i = 0; i < 6; ++i)
        REQUIRE(synth.getRegionView(i) == synth.getRegionById(NumericId<sfz::Region>{i}));
    REQUIRE(nullptr == synth.getRegionById(NumericId<sfz::Region>{6}));
    REQUIRE(nullptr == synth.getRegionById(NumericId<sfz::Region>{}));
}

TEST_CASE("[Synth] sample quality")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString("tests/TestFiles/sampleQuality.sfz", R"(
        <region> sample=kick.wav key=60
        <region> sample=kick.wav key=61 sample_quality=5
    )");

    // default sample quality
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == sfz::Default::sampleQuality);
    synth.allSoundOff();

    // default sample quality, freewheeling
    synth.enableFreeWheeling();
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == sfz::Default::freewheelingSampleQuality);
    synth.allSoundOff();
    synth.disableFreeWheeling();

    // user-defined sample quality
    synth.setSampleQuality(sfz::Synth::ProcessLive, 3);
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == 3);
    synth.allSoundOff();

    // user-defined sample quality, freewheeling
    synth.enableFreeWheeling();
    synth.setSampleQuality(sfz::Synth::ProcessFreewheeling, 8);
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == 8);
    synth.allSoundOff();
    synth.disableFreeWheeling();

    // region sample quality
    synth.noteOn(0, 61, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == 5);
    synth.allSoundOff();

    // region sample quality, freewheeling
    synth.enableFreeWheeling();
    synth.noteOn(0, 61, 100);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    REQUIRE(synth.getVoiceView(0)->getCurrentSampleQuality() == 5);
    synth.allSoundOff();
    synth.disableFreeWheeling();
}


TEST_CASE("[Synth] Sister voices")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sister_voices.sfz", R"(
        <region> key=61 sample=*sine
        <region> key=62 sample=*sine
        <region> key=62 sample=*sine
        <region> key=63 sample=*saw
        <region> key=63 sample=*saw
        <region> key=63 sample=*saw
    )");
    synth.noteOn(0, 61, 85);
    synth.renderBlock(buffer);
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(0)) == 1 );
    REQUIRE( synth.getVoiceView(0)->getNextSisterVoice() == synth.getVoiceView(0) );
    REQUIRE( synth.getVoiceView(0)->getPreviousSisterVoice() == synth.getVoiceView(0) );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 3 );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(1)) == 2 );
    REQUIRE( synth.getVoiceView(1)->getNextSisterVoice() == synth.getVoiceView(2) );
    REQUIRE( synth.getVoiceView(1)->getPreviousSisterVoice() == synth.getVoiceView(2) );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(2)) == 2 );
    REQUIRE( synth.getVoiceView(2)->getNextSisterVoice() == synth.getVoiceView(1) );
    REQUIRE( synth.getVoiceView(2)->getPreviousSisterVoice() == synth.getVoiceView(1) );
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 6 );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(3)) == 3 );
    REQUIRE( synth.getVoiceView(3)->getNextSisterVoice() == synth.getVoiceView(4) );
    REQUIRE( synth.getVoiceView(3)->getPreviousSisterVoice() == synth.getVoiceView(5) );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(4)) == 3 );
    REQUIRE( synth.getVoiceView(4)->getNextSisterVoice() == synth.getVoiceView(5) );
    REQUIRE( synth.getVoiceView(4)->getPreviousSisterVoice() == synth.getVoiceView(3) );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(5)) == 3 );
    REQUIRE( synth.getVoiceView(5)->getNextSisterVoice() == synth.getVoiceView(3) );
    REQUIRE( synth.getVoiceView(5)->getPreviousSisterVoice() == synth.getVoiceView(4) );
}

TEST_CASE("[Synth] Apply function on sisters")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sister_voices.sfz", R"(
        <region> key=63 sample=*saw
        <region> key=63 sample=*saw
        <region> key=63 sample=*saw
    )");
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(0)) == 3 );
    float start = 1.0f;
    sfz::SisterVoiceRing::applyToRing(synth.getVoiceView(0), [&](const sfz::Voice* v) {
        start += static_cast<float>(v->getTriggerEvent().number);
    });
    REQUIRE( start == 1.0f + 3.0f * 63.0f );
}

TEST_CASE("[Synth] Sisters and off-by")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sister_voices.sfz", R"(
        <region> key=62 sample=*sine
        <group> group=1 off_by=2 <region> key=62 sample=*sine
        <group> group=2 <region> key=63 sample=*saw
    )");
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(0)) == 2 );
    REQUIRE( synth.getNumActiveVoices() == 2 );
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 3 );
    for (unsigned i = 0; i < 100; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
    REQUIRE( sfz::SisterVoiceRing::countSisterVoices(synth.getVoiceView(0)) == 1 );
}

TEST_CASE("[Synth] Release (basic behavior with sample)")
{
    sfz::Synth synth;
    synth.setSamplesPerBlock(4096);
    sfz::AudioBuffer<float> buffer { 2, 4096 };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release_key_sample.sfz", R"(
        <region> key=62 sample=*sine
        <region> key=62 sample=closedhat.wav trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "closedhat.wav" } );
}

TEST_CASE("[Synth] Release key (basic behavior with sample)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release_key_sample.sfz", R"(
        <region> key=62 sample=closedhat.wav trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "closedhat.wav" } );
}

TEST_CASE("[Synth] Release key (pedal)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release_key_pedal.sfz", R"(
        <region> key=62 sample=*sine trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
}

TEST_CASE("[Synth] Release")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
}

TEST_CASE("[Synth] Release (pedal was already down)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.cc(0, 64, 127);
    synth.noteOn(0, 62, 85);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
}

TEST_CASE("[Synth] Release samples don't play unless there is another playing region that matches")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.noteOff(0, 62, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.cc(0, 64, 127);
    synth.noteOn(0, 62, 85);
    synth.noteOff(0, 62, 0);
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
}

TEST_CASE("[Synth] Release key (Different sustain CC)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sustain_cc=54
        <region> key=62 sample=*sine trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 54, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] Release (Different sustain CC)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sustain_cc=54
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 54, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    synth.cc(0, 54, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
}

TEST_CASE("[Synth] Release (don't check sustain)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global>sustain_cc=54 sustain_sw=off
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 54, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
}

TEST_CASE("[Synth] Release key (Different sostenuto CC)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sostenuto_cc=54
        <region> key=62 sample=*sine trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 54, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] Release (don't check sostenuto)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sostenuto_cc=54 sostenuto_sw=off
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 54, 127);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
}

TEST_CASE("[Synth] Release (Different sostenuto CC)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sostenuto_cc=54
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
        <region> key=64 sample=*silence
        <region> key=64 sample=*sine trigger=release
    )");
    SECTION("One note with sostenuto")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 54, 127);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 1 );
        synth.cc(3, 54, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 2 );
    }
    SECTION("Two notes, only one with sostenuto")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 54, 127);
        synth.noteOn(2, 64, 85);
        synth.noteOff(3, 62, 85);
        synth.noteOff(3, 64, 85);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 3 );
        synth.cc(4, 54, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 4 );
    }
}

TEST_CASE("[Synth] Release (sustain + sostenuto)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
        <region> key=64 sample=*silence
        <region> key=64 sample=*sine trigger=release
    )");
    SECTION("Sustain up first")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 66, 127);
        synth.cc(1, 64, 127);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 1 );
        synth.cc(3, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 1 );
        synth.cc(4, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 2 );
    }
    SECTION("Sostenuto up first")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 66, 127);
        synth.cc(1, 64, 127);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 1 );
        synth.cc(3, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 1 );
        synth.cc(4, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getNumActiveVoices() == 2 );
    }
}

TEST_CASE("[Synth] One shot regions with sustain + sostenuto")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/one_shot_sustain.sfz", R"(
        <region> key=60 sample=kick.wav loop_mode=one_shot
    )");
    SECTION("Sustain")
    {
        synth.noteOn(0, 60, 85);
        synth.cc(1, 64, 127);
        synth.noteOff(2, 60, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(1, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
    }
    SECTION("Sostenuto")
    {
        synth.noteOn(0, 60, 85);
        synth.cc(1, 66, 127);
        synth.noteOff(2, 60, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(1, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
    }
    SECTION("Sostenuto up first")
    {
        synth.noteOn(0, 60, 85);
        synth.cc(1, 66, 127);
        synth.cc(1, 64, 127);
        synth.noteOff(2, 60, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(3, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(4, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
    }
}

TEST_CASE("[Synth] Sustain threshold default")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 1);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
}

TEST_CASE("[Synth] Sustain threshold")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <global> sustain_lo=63
        <region> key=62 sample=*silence
        <region> key=62 sample=*sine trigger=release
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 1);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOn(0, 62, 85);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*sine" } );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*sine", "*silence" } );
    synth.cc(0, 64, 64);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> {"*sine", "*sine",  "*silence" } );
}

TEST_CASE("[Synth] Sustain")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sostenuto.sfz", R"(
        <region> sample=*sine
    )");

    SECTION("1 note")
    {
        synth.noteOn(0, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(1, 64, 1);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(3, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("2 notes")
    {
        synth.noteOn(0, 62, 85);
        synth.noteOn(0, 64, 85);
        synth.cc(1, 64, 1);
        synth.noteOff(2, 62, 85);
        synth.noteOff(2, 64, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 2 );
        synth.cc(3, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("1 note after the pedal is depressed")
    {
        synth.cc(0, 64, 1);
        synth.noteOn(1, 62, 85);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(3, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("2 notes, 1 after the pedal is depressed")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 64, 1);
        synth.noteOn(2, 64, 85);
        synth.noteOff(3, 62, 85);
        synth.noteOff(3, 64, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 2 );
        synth.cc(4, 64, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }
}

TEST_CASE("[Synth] Sostenuto")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sostenuto.sfz", R"(
        <region> sample=*sine
    )");

    SECTION("1 note")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 66, 1);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        synth.cc(3, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("2 notes")
    {
        synth.noteOn(0, 62, 85);
        synth.noteOn(0, 64, 85);
        synth.cc(1, 66, 1);
        synth.noteOff(2, 62, 85);
        synth.noteOff(2, 64, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 2 );
        synth.cc(3, 66, 0);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("1 note but after the pedal is depressed")
    {
        synth.cc(0, 66, 1);
        synth.noteOn(1, 62, 85);
        synth.noteOff(2, 62, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 0 );
    }

    SECTION("2 notes, 1 after the pedal is depressed")
    {
        synth.noteOn(0, 62, 85);
        synth.cc(1, 66, 1);
        synth.noteOn(2, 64, 85);
        synth.noteOff(3, 62, 85);
        synth.noteOff(3, 64, 85);
        synth.renderBlock(buffer);
        REQUIRE( numPlayingVoices(synth) == 1 );
        REQUIRE( getActiveVoices(synth)[0]->getTriggerEvent().number == 62 );
    }
}

TEST_CASE("[Synth] Release (Multiple notes, release_key ignores the pedal)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=*sine trigger=release_key
    )");
    synth.noteOn(0, 62, 85);
    synth.noteOn(0, 63, 78);
    synth.noteOn(0, 64, 34);
    synth.cc(0, 64, 127);
    synth.noteOff(0, 64, 0);
    synth.noteOff(0, 63, 2);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( activeVelocities(synth) == std::vector<float> { 34_norm, 78_norm, 85_norm} );
}

TEST_CASE("[Synth] Release (Multiple notes, release, cleared the delayed voices after)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=*silence
        <region> lokey=62 hikey=64 sample=*sine trigger=release
            loopmode=one_shot ampeg_attack=0.02 ampeg_release=0.1
    )");
    synth.noteOn(0, 62, 85);
    synth.noteOn(0, 63, 78);
    synth.noteOn(0, 64, 34);
    synth.cc(0, 64, 127);
    synth.noteOff(0, 64, 0);
    synth.noteOff(0, 63, 2);
    synth.noteOff(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 3 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    auto velocities = activeVelocities(synth);
    absl::c_sort(velocities);
    REQUIRE( velocities == std::vector<float> { 34_norm, 34_norm, 78_norm, 78_norm, 85_norm, 85_norm } );
    REQUIRE( synth.getLayerView(1)->delayedSustainReleases_.empty() );
}

TEST_CASE("[Synth] Release (Multiple notes after pedal is down, release, cleared the delayed voices after)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=*silence
        <region> lokey=62 hikey=64 sample=*sine trigger=release
            loopmode=one_shot ampeg_attack=0.02 ampeg_release=0.1
    )");
    synth.cc(0, 64, 127);
    synth.noteOn(1, 62, 85);
    synth.noteOn(1, 63, 78);
    synth.noteOn(1, 64, 34);
    synth.noteOff(2, 64, 0);
    synth.noteOff(2, 63, 2);
    synth.noteOff(2, 62, 3);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 3 );
    synth.cc(3, 64, 0);
    synth.renderBlock(buffer);
    auto velocities = activeVelocities(synth);
    absl::c_sort(velocities);
    REQUIRE( velocities == std::vector<float> { 34_norm, 34_norm, 78_norm, 78_norm, 85_norm, 85_norm } );
    REQUIRE( synth.getLayerView(1)->delayedSustainReleases_.empty() );
}

TEST_CASE("[Synth] Release (Multiple note ons during pedal down)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=*silence
        <region> lokey=62 hikey=64 sample=*sine trigger=release
            loopmode=one_shot ampeg_attack=0.02 ampeg_release=0.1
    )");
    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 127);
    synth.noteOff(0, 62, 0);
    synth.noteOn(0, 62, 78);
    synth.noteOff(0, 62, 2);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 2 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    auto velocities = activeVelocities(synth);
    absl::c_sort(velocities);
    REQUIRE( velocities == std::vector<float> { 78_norm, 78_norm, 85_norm, 85_norm } );
    REQUIRE( synth.getLayerView(1)->delayedSustainReleases_.empty() );
}

TEST_CASE("[Synth] No release sample after the main sample stopped sounding by default")
{
    sfz::Synth synth;
    synth.setSamplesPerBlock(4096);
    sfz::AudioBuffer<float> buffer { 2, 4096 };

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=closedhat.wav loop_mode=one_shot
        <region> lokey=62 hikey=64 sample=*sine trigger=release
            loopmode=one_shot ampeg_attack=0.02 ampeg_release=0.1
    )");
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    for (unsigned i = 0; i < 100; ++i) {
        synth.renderBlock(buffer);
    }
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOff(0, 62, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    for (unsigned i = 0; i < 100; ++i) {
        synth.renderBlock(buffer);
    }
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOff(0, 62, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    REQUIRE( synth.getLayerView(1)->delayedSustainReleases_.empty() );
}

TEST_CASE("[Synth] If rt_dead is active the release sample can sound after the attack sample died")
{
    sfz::Synth synth;
    synth.setSamplesPerBlock(4096);
    sfz::AudioBuffer<float> buffer { 2, 4096 };

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/release.sfz", R"(
        <region> lokey=62 hikey=64 sample=closedhat.wav loop_mode=one_shot
        <region> lokey=62 hikey=64 sample=*sine trigger=release
            loopmode=one_shot ampeg_attack=0.02 ampeg_release=0.1
    )");
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    for (unsigned i = 0; i < 100; ++i) {
        synth.renderBlock(buffer);
    }
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOff(0, 62, 0);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    synth.noteOn(0, 62, 85);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    for (unsigned i = 0; i < 100; ++i) {
        synth.renderBlock(buffer);
    }
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOff(0, 62, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    REQUIRE( synth.getLayerView(1)->delayedSustainReleases_.empty() );
}

TEST_CASE("[Synth] sw_default works at a global level")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path(), R"(
        <global> sw_default=36 sw_lokey=36 sw_hikey=39
        <region> sw_last=36 key=62 sample=*sine
        <region> sw_last=37 key=63 sample=*sine
    )");
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] sw_default works at a master level")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path(), R"(
        <master> sw_default=36 sw_lokey=36 sw_hikey=39
        <region> sw_last=36 key=62 sample=*sine
        <region> sw_last=37 key=63 sample=*sine
    )");
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] sw_default works at a group level")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path(), R"(
        <group> sw_default=36 sw_lokey=36 sw_hikey=39
        <region> sw_last=36 key=62 sample=*sine
        <region> sw_last=37 key=63 sample=*sine
    )");
    synth.noteOn(0, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] Used CCs")
{
    sfz::Synth synth;
    REQUIRE( !synth.getUsedCCs().any() );
    synth.loadSfzString(fs::current_path(), R"(
        <global> amplitude_cc1=100
        <group> volume_oncc2=5
        <region> locc4=64 hicc67=32 pan_cc5=200 sample=*sine
        <region> width_cc98=200 sample=*sine
        <region> position_cc42=200 pitch_oncc56=200 sample=*sine
        <region> start_locc44=120 hikey=-1 sample=*sine
    )");
    auto usedCCs = synth.getUsedCCs();
    REQUIRE( usedCCs.test(1) );
    REQUIRE( usedCCs.test(2) );
    REQUIRE( !usedCCs.test(3) );
    REQUIRE( usedCCs.test(4) );
    REQUIRE( usedCCs.test(5) );
    REQUIRE( !usedCCs.test(6) );
    REQUIRE( usedCCs.test(42) );
    REQUIRE( usedCCs.test(44) );
    REQUIRE( usedCCs.test(56) );
    REQUIRE( usedCCs.test(67) );
    REQUIRE( usedCCs.test(98) );
    REQUIRE( !usedCCs.test(127) );
}

TEST_CASE("[Synth] Used CCs EGs")
{
    sfz::Synth synth;
    REQUIRE( !synth.getUsedCCs().any() );
    synth.loadSfzString(fs::current_path(), R"(
        <region>
            ampeg_attack_oncc1=1
            ampeg_sustain_oncc2=2
            ampeg_start_oncc3=3
            ampeg_hold_oncc4=4
            ampeg_decay_oncc5=5
            ampeg_delay_oncc6=6
            ampeg_release_oncc7=7
            sample=*sine
        <region>
            pitcheg_attack_oncc11=11
            pitcheg_sustain_oncc12=12
            pitcheg_start_oncc13=13
            pitcheg_hold_oncc14=14
            pitcheg_decay_oncc15=15
            pitcheg_delay_oncc16=16
            pitcheg_release_oncc17=17
            sample=*sine
        <region>
            fileg_attack_oncc21=21
            fileg_sustain_oncc22=22
            fileg_start_oncc23=23
            fileg_hold_oncc24=24
            fileg_decay_oncc25=25
            fileg_delay_oncc26=26
            fileg_release_oncc27=27
            sample=*sine
    )");
    auto usedCCs = synth.getUsedCCs();
    REQUIRE( usedCCs.test(1) );
    REQUIRE( usedCCs.test(2) );
    REQUIRE( usedCCs.test(3) );
    REQUIRE( usedCCs.test(4) );
    REQUIRE( usedCCs.test(5) );
    REQUIRE( usedCCs.test(6) );
    REQUIRE( usedCCs.test(7) );
    // FIXME: enable when supported
    // REQUIRE( !usedCCs.test(8) );
    // REQUIRE( usedCCs.test(11) );
    // REQUIRE( usedCCs.test(12) );
    // REQUIRE( usedCCs.test(13) );
    // REQUIRE( usedCCs.test(14) );
    // REQUIRE( usedCCs.test(15) );
    // REQUIRE( usedCCs.test(16) );
    // REQUIRE( usedCCs.test(17) );
    // REQUIRE( !usedCCs.test(18) );
    // REQUIRE( usedCCs.test(21) );
    // REQUIRE( usedCCs.test(22) );
    // REQUIRE( usedCCs.test(23) );
    // REQUIRE( usedCCs.test(24) );
    // REQUIRE( usedCCs.test(25) );
    // REQUIRE( usedCCs.test(26) );
    // REQUIRE( usedCCs.test(27) );
    // REQUIRE( !usedCCs.test(28) );
}

TEST_CASE("[Synth] Activate also on the sustain CC")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path(), R"(
        <region> locc64=64 key=53 sample=*sine
    )");
    synth.noteOn(0, 53, 127);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.cc(1, 64, 127);
    synth.noteOn(2, 53, 127);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] Trigger also on the sustain CC")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path(), R"(
        <region> on_locc64=64 sample=*sine
    )");
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] end=-1 voices are immediately killed after triggering but they kill other voices")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> key=60 end=-1 sample=*sine
        <region> key=61 end=-1 sample=*silence
        <region> key=62 sample=*sine off_by=2
        <region> key=63 end=-1 sample=*saw group=2
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 61, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(1, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 0 );
}

TEST_CASE("[Synth] end=0 voices are immediately killed after triggering but they kill other voices")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> key=60 end=0 sample=*sine
        <region> key=61 end=0 sample=*silence
        <region> key=62 sample=*sine off_by=2
        <region> key=63 end=0 sample=*saw group=2
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 61, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(1, 63, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 0 );
}

TEST_CASE("[Synth] ampeg_sustain = 0 puts the ampeg envelope in free-running mode, which kills the voice almost instantly in most cases")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> key=60 sample=*sine ampeg_sustain=0
        <region> key=61 sample=*sine ampeg_sustain=0 ampeg_attack=0.1 ampeg_decay=0.1
    )");

    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
    synth.noteOn(0, 61, 85);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    // Render a bit; this does not kill the voice
    for (unsigned i = 0; i < 5; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
    // Render about half a second
    for (unsigned i = 0; i < 100; ++i)
        synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );
}

TEST_CASE("[Synth] Off by standard")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=2 sample=*saw transpose=12 key=60
        <region> group=2 off_by=1 sample=*triangle key=62
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(10, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    auto playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(62) );
    synth.noteOn(10, 60, 85);
    synth.renderBlock(buffer);
    playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(60) );
}

TEST_CASE("[Synth] Off by negative groups")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=-1 off_by=-2 sample=*saw transpose=12 key=60
        <region> group=-2 off_by=-1 sample=*triangle key=62
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(10, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    auto playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(62) );
    synth.noteOn(10, 60, 85);
    synth.renderBlock(buffer);
    playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(60) );
}

TEST_CASE("[Synth] Off by same group")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=1 sample=*saw transpose=12 key=60
        <region> group=1 off_by=1 sample=*triangle key=62
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(10, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    auto playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(62) );
    synth.noteOn(10, 60, 85);
    synth.renderBlock(buffer);
    playingVoices = getPlayingVoices(synth);
    REQUIRE( playingVoices.front()->getRegion()->keyRange.containsWithEnd(60) );
}

TEST_CASE("[Synth] Off by alone and repeated")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=1 sample=*sine key=60
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 2 );
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 3 );
}

TEST_CASE("[Synth] Off by with staccato notes")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=1 sample=*sine ampeg_release=2
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 1 );
    synth.noteOff(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 0 );
    REQUIRE( numActiveVoices(synth) == 1 );
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( numActiveVoices(synth) == 1 );
}


TEST_CASE("[Synth] Off by same note and group")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=1 sample=*saw transpose=12 key=60
        <region> group=1 off_by=1 sample=*triangle key=60
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( numPlayingVoices(synth) == 2 );
}


TEST_CASE("[Synth] Off by with CC switches")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <group> ampeg_decay=5 ampeg_sustain=0 ampeg_release=5 key=60
        <region> sample=*saw transpose=12   group=1   off_by=2 hicc4=63
        <region> sample=*triangle           group=2   off_by=1 locc4=64
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw" });
    synth.cc(0, 4, 127);
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*triangle" });
    synth.cc(0, 4, 0);
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw" });
}

TEST_CASE("[Synth] Off by a CC event")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=2 sample=*saw
        <region> group=2 hikey=-1 on_locc67=127 on_hicc67=127 sample=*sine
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw" });
    synth.cc(10, 67, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" });
}

TEST_CASE("[Synth] CC triggered off by a CC event")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> group=1 off_by=2 sample=*saw hikey=-1 on_locc64=126 on_hicc64=127
        <region> group=2 sample=*triangle hikey=-1 on_locc64=0 on_hicc64=1
    )");
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw" });
    synth.cc(0, 64, 0);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*triangle" });
}

TEST_CASE("[Synth] Off by a note-off event")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path(), R"(
        <region> key=60 group=1 off_by=2 sample=*saw
        <region> key=62 sample=*sine
        <region> key=62 trigger=release group=2 sample=*silence
    )");
    synth.noteOn(0, 60, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw" });
    synth.noteOn(0, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*saw", "*sine" });
    synth.noteOff(10, 62, 85);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*silence" });
}

TEST_CASE("[Synth] Initial values of CC")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

    synth.loadSfzString(fs::current_path() / "init_cc.sfz", R"(
        <region> sample=*sine
    )");

    REQUIRE(synth.getHdcc(111) == 0.0f);
    REQUIRE(synth.getDefaultHdcc(111) == 0.0f);
    REQUIRE(synth.getHdcc(7) == Approx(100.0f / 127)); // default volume
    REQUIRE(synth.getDefaultHdcc(7) == Approx(100.0f / 127));
    REQUIRE(synth.getHdcc(10) == 0.5f); // default pan
    REQUIRE(synth.getDefaultHdcc(10) == 0.5f);
    REQUIRE(synth.getHdcc(11) == 1.0f); // default expression
    REQUIRE(synth.getDefaultHdcc(11) == 1.0f);

    synth.hdcc(0, 10, 0.7f);
    synth.renderBlock(buffer);
    REQUIRE(synth.getHdcc(10) == 0.7f);
    REQUIRE(synth.getDefaultHdcc(10) == 0.5f);

    synth.loadSfzString(fs::current_path() / "init_cc_new_file.sfz", R"(
        <control> set_hdcc111=0.1234 set_cc112=77
        <region> sample=*sine
    )");

    REQUIRE(synth.getHdcc(111) == Approx(0.1234f));
    REQUIRE(synth.getDefaultHdcc(111) == Approx(0.1234f));
    REQUIRE(synth.getHdcc(112) == Approx(77.0f / 127));
    REQUIRE(synth.getDefaultHdcc(112) == Approx(77.0f / 127));
}

TEST_CASE("[Synth] Default ampeg_release")
{
    sfz::Synth synth;

    synth.loadSfzString(fs::current_path() / "default_release.sfz", R"(
        <region> sample=*sine
    )");

    REQUIRE(synth.getRegionView(0)->amplitudeEG.release > 0.0005f);
}

TEST_CASE("[Synth] Send CC vs. Automate CC")
{
    {
        sfz::Synth synth;
        sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

        synth.loadSfzString(fs::current_path() / "send_cc.sfz", R"(
            <region> sample=*sine
        )");

        synth.noteOn(0, 60, 100);
        synth.hdcc(1, 120, 0.0f);

        synth.renderBlock(buffer);
        REQUIRE(synth.getNumActiveVoices() == 0);
   }

    {
        sfz::Synth synth;
        sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };

        synth.loadSfzString(fs::current_path() / "automate_cc.sfz", R"(
            <region> sample=*sine
        )");

        synth.noteOn(0, 60, 100);
        synth.automateHdcc(1, 120, 0.0f);

        synth.renderBlock(buffer);
        REQUIRE(synth.getNumActiveVoices() == 1);
   }
}

TEST_CASE("[Keyswitches] Trigger from aftertouch extended CC")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/aftertouch_trigger.sfz", R"(
        <region> start_locc129=100 start_hicc129=127 sample=*saw
    )");
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 0);
    synth.channelAftertouch(0, 90);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 0);
    synth.channelAftertouch(0, 110);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 1);
    synth.channelAftertouch(0, 120);
    synth.renderBlock(buffer);
    REQUIRE(synth.getNumActiveVoices() == 2);
}

TEST_CASE("[Synth] Short empty files are turned into *silence")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/aftertouch_trigger.sfz", R"(
        <region> sample=silence.wav
    )");
    synth.dispatchMessage(client, 0, "/region0/sample", "", nullptr);
    std::vector<std::string> expected {
        "/region0/sample,s : { *silence }",
    };
    REQUIRE(messageList == expected);
}

TEST_CASE("[Synth] Sustain cancels release (Flex EG)")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/polyphony.sfz", R"(
        <control> hint_sustain_cancels_release=1
        <region> sample=*sine
            eg01_ampeg=1 eg01_sustain=2
            eg01_time1=0 eg01_level1=0.00
            eg01_time2=0.06 eg01_level2=0.92
            eg01_time3=1.00 eg01_level3=0.00 eg01_shape3=-3
    )");
    synth.noteOn(0, 60, 63 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOff(0, 60, 0 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
}

TEST_CASE("[Synth] Sustain cancels release (Flex EG) is off by default")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/polyphony.sfz", R"(
        <region> sample=*sine
            eg01_ampeg=1 eg01_sustain=2
            eg01_time1=0 eg01_level1=0.00
            eg01_time2=0.06 eg01_level2=0.92
            eg01_time3=1.00 eg01_level3=0.00 eg01_shape3=-3
    )");
    synth.noteOn(0, 60, 63 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOff(0, 60, 0 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
}

TEST_CASE("[Synth] Sustain cancels release")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/polyphony.sfz", R"(
        <control> hint_sustain_cancels_release=1
        <region> sample=*sine ampeg_release=10
    )");
    synth.noteOn(0, 60, 63 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOff(0, 60, 0 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
}

TEST_CASE("[Synth] Sustain cancels release is off by default")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/polyphony.sfz", R"(
        <region> sample=*sine ampeg_release=10
    )");
    synth.noteOn(0, 60, 63 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.noteOff(0, 60, 0 );
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
    synth.renderBlock(buffer);
    synth.renderBlock(buffer);
    synth.cc(0, 64, 127);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { } );
}

TEST_CASE("[Synth] Resets all controllers to default values")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/default_cc.sfz", R"(
        <control> set_cc56=64
        <region> sample=*sine
    )");
    REQUIRE( synth.getHdcc(56) == 64_norm );
    REQUIRE( synth.getHdcc(78) == 0.0f );
    synth.cc(0, 56, 10);
    synth.cc(0, 78, 100);
    synth.renderBlock(buffer);
    REQUIRE( synth.getHdcc(56) == 10_norm );
    REQUIRE( synth.getHdcc(78) == 100_norm );
    synth.cc(0, 121, 127);
    synth.cc(0, 121, 0);
    synth.renderBlock(buffer);
    REQUIRE( synth.getHdcc(56) == 64_norm );
    REQUIRE( synth.getHdcc(78) == 0.0f );
}

TEST_CASE("[Synth] Resetting all controllers changes the regions they choose, and lifts the pedal")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/reset_cc.sfz", R"(
        <control> set_cc56=64
        <global> key=60
        <region> sample=*sine locc56=0 hicc56=63
        <region> sample=*saw locc56=64 hicc56=127
        <region> sample=*triangle trigger=release
    )");
    synth.cc(0, 56, 10);
    synth.cc(0, 64, 127);
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );

    synth.cc(0, 121, 0);
    synth.noteOn(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*saw" } );
    synth.noteOff(0, 60, 100);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*triangle" } );
}

TEST_CASE("[Synth] Resetting all controllers returns a held one to where it is held")
{
    sfz::Synth synth;
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    const fs::path file = fs::current_path() / "tests/TestFiles/held_cc.sfz";
    const std::string instrument = R"(
        <control> set_cc56=64
        <region> key=60 sample=*sine locc56=0 hicc56=63
        <region> key=60 sample=*saw locc56=64 hicc56=127
        <region> hikey=-1 sample=*triangle on_locc56=1 on_hicc56=20
    )";
    synth.loadSfzString(file, instrument);
    synth.holdHdcc(0, 56, 10_norm);
    synth.renderBlock(buffer);
    REQUIRE( synth.getHdcc(56) == 10_norm );
    REQUIRE( synth.getDefaultHdcc(56) == 64_norm );
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*triangle" } );
    synth.allSoundOff();

    SECTION("Without starting the regions it triggers")
    {
        synth.cc(0, 56, 100);
        synth.cc(1, 121, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getHdcc(56) == 10_norm );
        REQUIRE( playingSamples(synth).empty() );
        synth.noteOn(0, 60, 100);
        synth.renderBlock(buffer);
        REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    }

    SECTION("Also after the same file is loaded again")
    {
        synth.loadSfzString(file, instrument);
        synth.cc(0, 121, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getHdcc(56) == 10_norm );
    }

    SECTION("But not after another file is loaded")
    {
        synth.loadSfzString(fs::current_path() / "tests/TestFiles/other_cc.sfz", instrument);
        synth.cc(0, 121, 0);
        synth.renderBlock(buffer);
        REQUIRE( synth.getHdcc(56) == 64_norm );
    }
}

TEST_CASE("[Synth] Sequences also work on cc triggers")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sequence_cc_triggers.sfz", R"(
        <global> seq_length=3
        <region> sample=*sine hikey=-1 start_locc61=0 start_hicc61=64 seq_position=1
        <region> sample=*saw hikey=-1 start_locc61=0 start_hicc61=64 seq_position=2
    )");
    synth.cc(0, 61, 10);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine" } );
    synth.cc(0, 61, 20);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*saw" } );
    synth.cc(0, 61, 21);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*saw" } );
    synth.cc(0, 61, 22);
    synth.renderBlock(buffer);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*saw", "*sine" } );
}

TEST_CASE("[Synth] Loading resets note and octave offsets")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/octave_offset.sfz", R"(
        <control> note_offset=1 octave_offset=-1
        <region> sample=*sine
    )");
    synth.dispatchMessage(client, 0, "/note_offset", "", nullptr);
    synth.dispatchMessage(client, 0, "/octave_offset", "", nullptr);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/octave_offset.sfz", R"(
        <region> sample=*sine
    )");
    synth.dispatchMessage(client, 0, "/note_offset", "", nullptr);
    synth.dispatchMessage(client, 0, "/octave_offset", "", nullptr);
    std::vector<std::string> expected {
        "/note_offset,i : { 1 }",
        "/octave_offset,i : { -1 }",
        "/note_offset,i : { 0 }",
        "/octave_offset,i : { 0 }",
    };
    REQUIRE(messageList == expected);
}


TEST_CASE("[Synth] Default CC values")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/default.sfz", R"(
        <region> sample=*sine
    )");
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc7/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc10/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc11/value", "", nullptr);

    std::vector<std::string> expected {
        "/cc7/value,f : { 0.787402 }",
        "/cc10/value,f : { 0.5 }",
        "/cc11/value,f : { 1 }",
    };
    REQUIRE(messageList == expected);
}

TEST_CASE("[Synth] Loading a new file doesn't reset the midi state")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sine.sfz", R"(
        <region> sample=*sine
    )");

    synth.hdcc(10, 63, 0.4f);
    synth.hdcc(10, 7, 0.41f);
    synth.hdcc(10, 10, 0.42f);
    synth.hdcc(10, 11, 0.43f);
    synth.hdChannelAftertouch(20, 0.1f);
    synth.hdPolyAftertouch(30, 64, 0.2f);
    synth.hdPitchWheel(40, 0.3f);
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc63/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc7/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc10/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc11/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/aftertouch", "", nullptr);
    synth.dispatchMessage(client, 0, "/poly_aftertouch/64", "", nullptr);
    synth.dispatchMessage(client, 0, "/pitch_bend", "", nullptr);

    synth.loadSfzString(fs::current_path() / "tests/TestFiles/saw.sfz", R"(
        <region> sample=*saw
    )");
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc63/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc7/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc10/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/cc11/value", "", nullptr);
    synth.dispatchMessage(client, 0, "/aftertouch", "", nullptr);
    synth.dispatchMessage(client, 0, "/poly_aftertouch/64", "", nullptr);
    synth.dispatchMessage(client, 0, "/pitch_bend", "", nullptr);

    std::vector<std::string> expected {
        "/cc63/value,f : { 0.4 }",
        "/cc7/value,f : { 0.41 }",
        "/cc10/value,f : { 0.42 }",
        "/cc11/value,f : { 0.43 }",
        "/aftertouch,f : { 0.1 }",
        "/poly_aftertouch/64,f : { 0.2 }",
        "/pitch_bend,f : { 0.3 }",
        "/cc63/value,f : { 0.4 }",
        "/cc7/value,f : { 0.41 }",
        "/cc10/value,f : { 0.42 }",
        "/cc11/value,f : { 0.43 }",
        "/aftertouch,f : { 0.1 }",
        "/poly_aftertouch/64,f : { 0.2 }",
        "/pitch_bend,f : { 0.3 }",
    };
    REQUIRE(messageList == expected);
}

TEST_CASE("[Synth] Reloading a file ignores the `set_ccN` opcodes")
{
    sfz::Synth synth;
    std::vector<std::string> messageList;
    sfz::Client client(&messageList);
    client.setReceiveCallback(&simpleMessageReceiver);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sine.sfz", R"(
        <control> set_cc1=0
        <region> sample=*sine
    )");

    synth.hdcc(10, 1, 0.4f);
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc1/value", "", nullptr);

    // Same file
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/sine.sfz", R"(
        <control> set_cc1=0
        <region> sample=*sine
    )");
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc1/value", "", nullptr);

    // Different file
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/saw.sfz", R"(
        <control> set_cc1=0
        <region> sample=*saw
    )");
    synth.renderBlock(buffer);
    synth.dispatchMessage(client, 0, "/cc1/value", "", nullptr);

    std::vector<std::string> expected {
        "/cc1/value,f : { 0.4 }",
        "/cc1/value,f : { 0.4 }",
        "/cc1/value,f : { 0 }",
    };

    REQUIRE(messageList == expected);
}

TEST_CASE("[Synth] Reuse offed voices in the last case scenario for new notes")
{
    sfz::Synth synth;
    synth.setNumVoices(2);
    sfz::AudioBuffer<float> buffer { 2, static_cast<unsigned>(synth.getSamplesPerBlock()) };
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/polyphony.sfz", R"(
        <region> sample=*sine ampeg_release=10
    )");
    synth.noteOn(0, 60, 63);
    synth.renderBlock(buffer);
    REQUIRE( playingNotes(synth) == std::vector<int> { 60 } );
    for (int i = 61; i < 80; ++i) {
        synth.noteOn(0, i, 63);
        synth.renderBlock(buffer);
        auto notes = playingNotes(synth);
        std::sort(notes.begin(), notes.end());
        REQUIRE( notes == std::vector<int> { i - 1, i } );
    }
}

TEST_CASE("[Synth] Freewheeling waits for samples that nobody has started to load")
{
    // Rendering starts right after the note, usually before the dispatching thread has woken up.
    // Without the wait the voice runs out of preloaded frames and ends there. The second time the
    // note plays its file is there already, so both have to sound the same.
    constexpr int blockSize { 1024 };
    constexpr int blocks { 10 };
    const auto play = [](sfz::Synth& synth) {
        std::vector<float> output;
        sfz::AudioBuffer<float> buffer { 2, blockSize };
        synth.noteOn(0, 60, 127);
        for (int block = 0; block < blocks; ++block) {
            synth.renderBlock(buffer);
            const auto left = buffer.getConstSpan(0);
            output.insert(output.end(), left.begin(), left.end());
        }
        synth.allSoundOff();
        return output;
    };

    int cutShort { 0 };
    for (int round = 0; round < 50; ++round) {
        sfz::Synth synth;
        synth.enableFreeWheeling();
        synth.setSampleRate(44100);
        synth.setSamplesPerBlock(blockSize);
        synth.setPreloadSize(256);
        synth.loadSfzString(fs::current_path() / "tests/TestFiles/freewheeling.sfz",
            "<region> sample=looped_flute.wav loop_mode=one_shot");
        const auto first = play(synth);
        const auto second = play(synth);
        cutShort += (first != second);
    }
    REQUIRE( cutShort == 0 );
}

TEST_CASE("[Synth] The host can send numbers which are out of range")
{
    constexpr int blockSize { 256 };
    sfz::Synth synth;
    synth.setSamplesPerBlock(blockSize);
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/out_of_range.sfz", R"(
        <region> sample=*sine
        <region> trigger=release sample=*sine
    )");
    sfz::AudioBuffer<float> buffer { 2, blockSize };

    for (int note : { -1, 128, 100000 }) {
        synth.hdNoteOn(0, note, 1.0f);
        synth.hdNoteOff(0, note, 0.0f);
        synth.hdPolyAftertouch(0, note, 0.5f);
    }
    for (int cc : { -1, int(sfz::config::numCCs), 100000 }) {
        synth.hdcc(0, cc, 0.5f);
        synth.automateHdcc(0, cc, 0.5f);
        REQUIRE( synth.getHdcc(cc) == 0.0f );
        REQUIRE( synth.getDefaultHdcc(cc) == 0.0f );
    }
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 0 );

    synth.setNumVoices(0);
    REQUIRE( synth.getNumVoices() == 1 );
    synth.hdNoteOn(0, 127, 1.0f);
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumActiveVoices() == 1 );
}

TEST_CASE("[Synth] A file cannot use the CC number after the last one")
{
    constexpr int blockSize { 256 };
    const auto sfzWithCC = [](int cc) {
        const std::string n = std::to_string(cc);
        return "<control> set_cc" + n + "=64 set_hdcc" + n + "=0.5 label_cc" + n + "=Knob\n"
            "<region> sample=*sine lfo1_freq=1 lfo1_pitch=10"
            " delay_oncc" + n + "=1 offset_oncc" + n + "=1 end_oncc" + n + "=1"
            " loop_start_oncc" + n + "=1 loop_end_oncc" + n + "=1"
            " lfo1_delay_oncc" + n + "=1 lfo1_fade_oncc" + n + "=1";
    };
    const auto load = [&](sfz::Synth& synth, int cc) {
        synth.setSamplesPerBlock(blockSize);
        synth.loadSfzString(fs::current_path() / "tests/TestFiles/cc_limit.sfz", sfzWithCC(cc));
        REQUIRE( synth.getNumRegions() == 1 );
    };
    const auto hasLabel = [](const sfz::Synth& synth, int cc) {
        return absl::c_any_of(synth.getCCLabels(),
            [cc](const sfz::CCNamePair& label) { return label.first == cc; });
    };

    sfz::Synth last;
    load(last, sfz::config::numCCs - 1);
    REQUIRE( last.getDefaultHdcc(sfz::config::numCCs - 1) == 0.5f );
    REQUIRE( hasLabel(last, sfz::config::numCCs - 1) );
    REQUIRE( last.getRegionView(0)->delayCC.size() == 1 );
    REQUIRE( last.getRegionView(0)->lfos[0].delayCC.size() == 1 );

    sfz::Synth past;
    load(past, sfz::config::numCCs);
    REQUIRE( !hasLabel(past, sfz::config::numCCs) );
    const sfz::Region& region = *past.getRegionView(0);
    REQUIRE( region.delayCC.empty() );
    REQUIRE( region.offsetCC.empty() );
    REQUIRE( region.endCC.empty() );
    REQUIRE( region.loopStartCC.empty() );
    REQUIRE( region.loopEndCC.empty() );
    REQUIRE( region.lfos[0].delayCC.empty() );
    REQUIRE( region.lfos[0].fadeCC.empty() );

    sfz::AudioBuffer<float> buffer { 2, blockSize };
    past.hdNoteOn(0, 60, 1.0f);
    past.renderBlock(buffer);
    REQUIRE( past.getNumActiveVoices() == 1 );
}

namespace {
// A sample that a test can take away, put back or damage, and a synth that preloads the start of it
class LosableSample {
public:
    static constexpr int blockSize { 1024 };

    explicit LosableSample(const std::string& name = "kick.flac")
        : original_(fs::current_path() / "tests/TestFiles" / name)
        , directory_(fs::temp_directory_path()
            / ("sfizz_losable_sample_" + std::to_string(std::random_device {}())))
    {
        fs::create_directories(directory_);
        putBack();
    }
    ~LosableSample()
    {
        std::error_code ec;
        fs::remove_all(directory_, ec);
    }
    fs::path path() const { return directory_ / original_.filename(); }
    void putBack() { fs::copy_file(original_, path(), fs::copy_options::overwrite_existing); }
    void replaceWithShorter()
    {
        fs::copy_file(fs::current_path() / "tests/TestFiles/root_key_38.flac", path(),
            fs::copy_options::overwrite_existing);
    }
    void load(sfz::Synth& synth, const std::string& opcodes, uint32_t preloadSize = 256) const
    {
        synth.enableFreeWheeling();
        synth.setSampleRate(44100);
        synth.setSamplesPerBlock(blockSize);
        synth.setPreloadSize(preloadSize);
        synth.loadSfzString(directory_ / "losable.sfz",
            "<region> " + opcodes + " sample=" + original_.filename().string());
    }
    void prepare(sfz::Synth& synth, uint32_t preloadSize = 256) const
    {
        load(synth, "loop_mode=one_shot", preloadSize);
        REQUIRE( synth.getNumPreloadedSamples() == 1 );
    }
    static void playBlock(sfz::Synth& synth)
    {
        sfz::AudioBuffer<float> buffer { 2, blockSize };
        synth.noteOn(0, 60, 127);
        synth.renderBlock(buffer);
    }
    static std::vector<float> playToTheEnd(sfz::Synth& synth)
    {
        std::vector<float> output;
        sfz::AudioBuffer<float> buffer { 2, blockSize };
        synth.allSoundOff();
        synth.noteOn(0, 60, 127);
        for (int block = 0; block < 45; ++block) {
            synth.renderBlock(buffer);
            for (int channel = 0; channel < 2; ++channel) {
                const auto samples = buffer.getConstSpan(channel);
                output.insert(output.end(), samples.begin(), samples.end());
            }
        }
        return output;
    }

private:
    fs::path original_;
    fs::path directory_;
};
constexpr int LosableSample::blockSize;
}

TEST_CASE("[Synth] A sample file that is gone when a voice needs the rest of it is counted")
{
    LosableSample sample;
    sfz::Synth synth;
    sample.prepare(synth);

    sfz::AudioBuffer<float> buffer { 2, LosableSample::blockSize };
    fs::remove(sample.path());
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );

    // Back in place the file plays, and is not counted again
    sample.putBack();
    synth.allSoundOff();
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}

TEST_CASE("[Synth] A sample file that cannot be read to preload it is counted for each voice that needs it")
{
    LosableSample sample;
    fs::ofstream(sample.path(), std::ios::binary | std::ios::trunc) << "not a sound file";
    sfz::Synth synth;
    synth.enableFreeWheeling();
    synth.setSamplesPerBlock(LosableSample::blockSize);
    synth.loadSfzString(sample.path().parent_path() / "losable.sfz", "<region> loop_mode=one_shot sample=kick.flac");
    REQUIRE( synth.getNumPreloadedSamples() == 0 );
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );

    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
}

TEST_CASE("[Synth] A wavetable file that cannot be read is counted for each voice that needs it")
{
    LosableSample sample { "ramp_wave.wav" };
    sfz::Synth reference;
    sample.load(reference, "oscillator=on");
    const auto expected = LosableSample::playToTheEnd(reference);
    REQUIRE( reference.getNumFailedSampleLoads() == 0 );

    fs::ofstream(sample.path(), std::ios::binary | std::ios::trunc) << "not a sound file";
    sfz::Synth synth;
    sample.load(synth, "oscillator=on");
    REQUIRE( synth.getNumRegions() == 1 );
    LosableSample::playBlock(synth);
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
    REQUIRE( synth.getNumActiveVoices() == 0 );

    sample.putBack();
    sample.load(synth, "oscillator=on");
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
}

TEST_CASE("[Synth] A short sample file that ends early every time plays as far as it goes")
{
    LosableSample sample { "root_key_38.wav" };
    fs::resize_file(sample.path(), fs::file_size(sample.path()) / 2);
    sfz::Synth synth;
    sample.prepare(synth);
    const auto output = LosableSample::playToTheEnd(synth);
    REQUIRE( absl::c_any_of(output, [](float x) { return x != 0.0f; }) );
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );
}

TEST_CASE("[Synth] A sample without any sound in it loads and plays nothing")
{
    LosableSample sample { "ramp_wave.wav" };
    // The header of a WAV file, with the size of its data set to none
    fs::resize_file(sample.path(), 44);
    fs::fstream stream(sample.path(), std::ios::binary | std::ios::in | std::ios::out);
    stream.seekp(40);
    stream.write("\0\0\0\0", 4);
    stream.close();

    for (const char* opcodes : { "oscillator=on", "loop_mode=one_shot" }) {
        sfz::Synth synth;
        sample.load(synth, opcodes);
        const auto output = LosableSample::playToTheEnd(synth);
        REQUIRE( absl::c_all_of(output, [](float x) { return x == 0.0f; }) );
        REQUIRE( synth.getNumFailedSampleLoads() == 0 );
    }
}

TEST_CASE("[Synth] A sample that is not there when the instrument loads is counted for each voice that needs it")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/missing.sfz", R"(
        <region> key=60 sample=*sine
        <region> key=60 sample=samples/b.wav
        <region> key=61 sample=samples/b.wav direction=reverse
        <region> key=61 sample=a.wav oscillator=on
        <region> key=62 sample=c.wav end=-1
        <region> key=63 seq_length=2 seq_position=2 sample=a.wav
        <region> key=64
        <region> key=65 sample=kick.wav
    )");
    REQUIRE( synth.getNumRegions() == 8 );
    REQUIRE( synth.getNumPlayableRegions() == 2 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "a.wav", "samples/b.wav" } );
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );

    const auto failuresOf = [&](int key) {
        const auto before = synth.getNumFailedSampleLoads();
        synth.noteOn(0, key, 100);
        return synth.getNumFailedSampleLoads() - before;
    };
    CHECK( failuresOf(60) == 1 );
    CHECK( failuresOf(61) == 2 );
    CHECK( failuresOf(62) == 0 ); // Such a region never plays
    CHECK( failuresOf(63) == 0 );
    CHECK( failuresOf(63) == 1 );
    CHECK( failuresOf(64) == 0 ); // This one has nothing to play
    CHECK( failuresOf(65) == 0 );
    CHECK( playingSamples(synth) == std::vector<std::string> { "*sine", "kick.wav" } );
}

TEST_CASE("[Synth] A region without its sample leaves the other voices alone")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/missing_choke.sfz", R"(
        <region> key=60 group=1 off_by=2 sample=*sine
        <region> key=61 group=2 sample=missing.wav
        <region> key=62 group=3 polyphony=1 sample=*saw
        <region> key=62 group=3 polyphony=1 sample=missing.wav
    )");
    synth.noteOn(0, 60, 100);
    synth.noteOn(0, 61, 100);
    synth.noteOn(0, 62, 100);
    REQUIRE( playingSamples(synth) == std::vector<std::string> { "*sine", "*saw" } );
}

TEST_CASE("[Synth] A region without its sample changes nothing about how the others sound")
{
    std::string playing = "<region> key=60 sample=*sine";
    std::string missing;
    SECTION("Its controllers")
    {
        missing = "<region> key=61 sample=missing.wav cutoff=500 cutoff_oncc7=1200 pan_oncc10=20 amplitude_oncc11=50";
    }
    SECTION("Its output")
    {
        playing = "<effect> directtomain=50 fx1tomix=50 " + playing + " effect1=100";
        missing = "<region> key=61 sample=missing.wav output=1";
    }

    const auto render = [](const std::string& sfz) {
        constexpr int blockSize { 256 };
        sfz::Synth synth;
        synth.setSamplesPerBlock(blockSize);
        synth.loadSfzString(fs::current_path() / "tests/TestFiles/missing_others.sfz", sfz);
        synth.cc(0, 7, 50);
        synth.cc(0, 10, 20);
        synth.cc(0, 11, 60);
        synth.noteOn(0, 60, 127);
        std::vector<float> output;
        sfz::AudioBuffer<float> buffer { 2, blockSize };
        for (int block = 0; block < 8; ++block) {
            synth.renderBlock(buffer);
            for (int channel = 0; channel < 2; ++channel) {
                const auto samples = buffer.getConstSpan(channel);
                output.insert(output.end(), samples.begin(), samples.end());
            }
        }
        return output;
    };
    const auto expected = render(playing);
    REQUIRE( absl::c_any_of(expected, [](float x) { return x != 0.0f; }) );
    REQUIRE( render(playing + "\n" + missing) == expected );
    REQUIRE( render(missing + "\n" + playing) == expected );
}

TEST_CASE("[Synth] A region without its sample follows its keyswitches")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/missing_keyswitches.sfz", R"(
        <global> sw_lokey=24 sw_hikey=25 sw_default=24 key=60
        <region> sw_last=24 sample=*sine
        <region> sw_last=25 sample=last.wav
        <region> sw_down=26 sample=down.wav
        <region> sw_up=27 sample=up.wav
        <region> sw_previous=60 sample=previous.wav
    )");
    const auto failures = [&] {
        const auto before = synth.getNumFailedSampleLoads();
        synth.noteOn(0, 60, 100);
        return synth.getNumFailedSampleLoads() - before;
    };
    CHECK( failures() == 1 );
    synth.noteOn(0, 27, 100);
    CHECK( failures() == 0 );
    CHECK( failures() == 1 );
    synth.noteOn(0, 26, 100);
    CHECK( failures() == 1 );
    synth.noteOn(0, 25, 100);
    CHECK( failures() == 2 );
}

TEST_CASE("[Synth] Reloading an instrument finds a sample that is back, and misses one that is gone")
{
    LosableSample sample;
    sfz::Synth synth;
    fs::remove(sample.path());
    sample.load(synth, "loop_mode=one_shot");
    REQUIRE( synth.getNumPlayableRegions() == 0 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "kick.flac" } );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
    REQUIRE( synth.getNumActiveVoices() == 0 );

    sample.putBack();
    sample.prepare(synth);
    REQUIRE( synth.getNumPlayableRegions() == 1 );
    REQUIRE( synth.getMissingFiles().empty() );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
    REQUIRE( synth.getNumActiveVoices() == 1 );

    fs::remove(sample.path());
    sample.load(synth, "loop_mode=one_shot");
    REQUIRE( synth.getNumPlayableRegions() == 0 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "kick.flac" } );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
}

TEST_CASE("[Synth] Every note counts while an included file is missing")
{
    sfz::Synth synth;
    const auto path = fs::current_path() / "tests/TestFiles/missing_include.sfz";
    synth.loadSfzString(path, "#include \"keys/upper.sfz\"\n<region> key=60 sample=*sine");
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "keys/upper.sfz" } );
    synth.noteOn(0, 60, 100);
    synth.noteOff(0, 60, 100);
    synth.noteOn(0, 72, 100);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );

    synth.loadSfzString(path, "<region> key=60 sample=*sine");
    REQUIRE( synth.getMissingFiles().empty() );
    synth.noteOn(0, 60, 100);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
}

TEST_CASE("[Synth] An instrument that cannot be loaded without its included files names them")
{
    LosableSample sample;
    const fs::path path = sample.path().parent_path() / "included.sfz";
    const std::string sfz = "#include \"upper.sfz\"\n#include \"lower.sfz\"\n#include \"upper.sfz\"\n";
    fs::ofstream(path) << sfz;

    sfz::Synth synth;
    const auto load = [&](bool fromFile) { return fromFile ? synth.loadSfzFile(path) : synth.loadSfzString(path, sfz); };
    const bool fromFile = GENERATE(false, true);
    REQUIRE( !load(fromFile) );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "lower.sfz", "upper.sfz" } );
    synth.noteOn(0, 60, 100);
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );

    for (const char* name : { "lower.sfz", "upper.sfz" })
        fs::ofstream(path.parent_path() / name) << "<region> sample=*sine\n";
    REQUIRE( load(fromFile) );
    REQUIRE( synth.getMissingFiles().empty() );

    for (const char* name : { "lower.sfz", "upper.sfz" })
        fs::remove(path.parent_path() / name);
    REQUIRE( !load(fromFile) );
    REQUIRE( synth.getMissingFiles().size() == 2 );
    REQUIRE( !synth.loadSfzString(path.parent_path() / "empty.sfz", "") );
    REQUIRE( synth.getMissingFiles().empty() );
}

TEST_CASE("[Synth] Missing files can be left out of the count until the next load")
{
    LosableSample sample;
    sfz::Synth synth;
    const auto load = [&] {
        synth.enableFreeWheeling();
        synth.setSamplesPerBlock(LosableSample::blockSize);
        synth.setPreloadSize(256);
        synth.loadSfzString(sample.path().parent_path() / "losable.sfz",
            "#include \"gone.sfz\"\n"
            "<region> key=60 loop_mode=one_shot sample=kick.flac\n"
            "<region> key=61 sample=gone.wav");
        REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "gone.sfz", "gone.wav" } );
    };
    load();
    synth.ignoreMissingFiles();
    synth.noteOn(0, 61, 127);
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );
    fs::remove(sample.path());
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );

    sample.putBack();
    load();
    synth.noteOn(0, 61, 127);
    REQUIRE( synth.getNumFailedSampleLoads() == 3 );
}

TEST_CASE("[Synth] An embedded sample with more than two channels is missing")
{
    sfz::Synth synth;
    synth.loadSfzString(fs::current_path() / "tests/TestFiles/embedded.sfz",
        "<sample> name=three.wav "
        "base64data=UklGRioAAABXQVZFZm10IBAAAAABAAMARKwAAJgJBAAGABAAZGF0YQYAAAAJAAkACQA=\n"
        "<region> sample=three.wav <region> sample=*sine");
    REQUIRE( synth.getNumPlayableRegions() == 1 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "three.wav" } );
}

TEST_CASE("[Files] A file that cannot be read is not loaded")
{
    LosableSample sample { "root_key_38.wav" };
    sfz::FilePool pool;
    pool.setRootDirectory(sample.path().parent_path());
    const sfz::FileId id { "root_key_38.wav" };

    SECTION("Not a sound file")
    {
        fs::ofstream(sample.path(), std::ios::binary | std::ios::trunc) << "not a sound file";
    }
    SECTION("Gone")
    {
        fs::remove(sample.path());
    }
    REQUIRE( !pool.loadFile(id) );
    REQUIRE( pool.getNumPreloadedSamples() == 0 );

    sample.putBack();
    REQUIRE( pool.loadFile(id) );
}

TEST_CASE("[Synth] A sample file that is gone is not counted while all of it is in memory")
{
    LosableSample sample;
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    SECTION("Read for an earlier voice")
    {
        sample.prepare(synth);
        LosableSample::playBlock(synth);
    }
    SECTION("Preloaded")
    {
        sample.prepare(synth, 1 << 20);
    }

    fs::remove(sample.path());
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );
}

TEST_CASE("[Synth] A sample file that got shorter since it was preloaded is counted until it is back")
{
    LosableSample sample;
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    sample.prepare(synth);

    SECTION("Cut off")
    {
        fs::resize_file(sample.path(), fs::file_size(sample.path()) / 2);
    }
    SECTION("Replaced by a sound one")
    {
        sample.replaceWithShorter();
    }
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );

    sample.putBack();
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}

TEST_CASE("[Synth] A change of the preload size does not take another file for the sample")
{
    LosableSample sample;
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    sample.prepare(synth);

    SECTION("A shorter one")
    {
        sample.replaceWithShorter();
    }
    SECTION("None")
    {
        fs::remove(sample.path());
    }
    synth.setPreloadSize(1 << 20);
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );

    sample.putBack();
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}

TEST_CASE("[Synth] What a failed read left of a sample is freed when the next one does not open the file")
{
    LosableSample sample;
    sfz::Synth synth;
    sample.prepare(synth);
    const int allocatedBytes = synth.getAllocatedBytes();

    sample.replaceWithShorter();
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
    REQUIRE( synth.getAllocatedBytes() > allocatedBytes );

    synth.allSoundOff();
    fs::remove(sample.path());
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
    REQUIRE( synth.getAllocatedBytes() == allocatedBytes );
}

#if !defined(_WIN32)
namespace {
// Lets this process open one more file at a time and no second one next to it
class OneMoreFile {
public:
    OneMoreFile()
    {
        REQUIRE( getrlimit(RLIMIT_NOFILE, &before_) == 0 );
        const int lowestFree = dup(STDIN_FILENO);
        REQUIRE( lowestFree >= 0 );
        close(lowestFree);
        rlimit limit = before_;
        limit.rlim_cur = static_cast<rlim_t>(lowestFree) + 1;
        REQUIRE( setrlimit(RLIMIT_NOFILE, &limit) == 0 );
    }
    ~OneMoreFile() { setrlimit(RLIMIT_NOFILE, &before_); }

private:
    rlimit before_;
};
}

namespace {
// A named pipe in the place of a sample. Whoever opens the sample waits there for the test, which
// can change what is in that place before the reader gets any data or the end of the file.
class SamplePipe {
public:
    explicit SamplePipe(const fs::path& path)
        : path_(path)
    {
        const fs::path pipe = path_.parent_path() / "pipe";
        REQUIRE( mkfifo(pipe.c_str(), 0600) == 0 );
        fs::rename(pipe, path_);
    }
    ~SamplePipe()
    {
        if (hasEnded_)
            return;
        // A test that failed leaves nobody waiting here
        if (!isOpen())
            open();
        std::error_code ec;
        fs::remove(path_, ec);
        end();
    }
    bool isOpen() const { return end_ >= 0; }
    // Returns once a reader has the pipe open
    void waitForReader()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!open() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        REQUIRE( isOpen() );
    }
    void write(const std::string& data)
    {
        REQUIRE( ::write(end_, data.data(), data.size()) == static_cast<ssize_t>(data.size()) );
    }
    void end()
    {
        if (isOpen())
            close(end_);
        end_ = -1;
        hasEnded_ = true;
    }

private:
    bool open()
    {
        end_ = ::open(path_.c_str(), O_WRONLY | O_NONBLOCK); // fails while there is no reader
        if (isOpen())
            fcntl(end_, F_SETFL, 0);
        return isOpen();
    }

    fs::path path_;
    int end_ { -1 };
    bool hasEnded_ { false };
};

std::string readBytes(const fs::path& path)
{
    fs::ifstream stream(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(stream), {} };
}

// In one step, for a reader that is about to open the file
void replaceFile(const fs::path& path, const std::string& bytes)
{
    const fs::path copy = path.parent_path() / "copy";
    fs::ofstream(copy, std::ios::binary) << bytes;
    fs::rename(copy, path);
}

#if !defined(SFIZZ_USE_SNDFILE)
constexpr size_t flacHeaderSize { 42 };

// A FLAC file can be read from a pipe when it has nothing between its header and the sound
std::string withoutFlacMetadata(const std::string& bytes)
{
    const auto byte = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    size_t position { 4 };
    bool isLast { false };
    while (!isLast) {
        isLast = byte(position) & 0x80;
        position += 4 + (byte(position + 1) << 16 | byte(position + 2) << 8 | byte(position + 3));
    }
    std::string header = bytes.substr(0, flacHeaderSize);
    header[4] = static_cast<char>(byte(4) | 0x80);
    return header + bytes.substr(position);
}
#endif
}

TEST_CASE("[Synth] A sample file that cannot be read for its information is counted for each voice that needs it")
{
    LosableSample sample { "looped_flute.wav" };
    sfz::Synth reference;
    sample.load(reference, "");
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    SECTION("It did not open the first time")
    {
        const std::string bytes = readBytes(sample.path());
        std::future<void> load;
        SamplePipe pipe { sample.path() };
        load = std::async(std::launch::async, [&] { sample.load(synth, ""); });
        pipe.waitForReader();
        replaceFile(sample.path(), bytes);
        pipe.end();
        load.get();
    }
    SECTION("It did not open again for its loops and root key")
    {
        OneMoreFile limit;
        sample.load(synth, "");
    }
    SECTION("It is unknown whether it is there")
    {
        fs::remove(sample.path());
        fs::create_symlink(sample.path().filename(), sample.path());
        sample.load(synth, "");
        fs::remove(sample.path());
        sample.putBack();
    }
    REQUIRE( synth.getNumRegions() == 1 );
    LosableSample::playBlock(synth);
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
    REQUIRE( synth.getNumActiveVoices() == 0 );

    sample.load(synth, "");
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 2 );
}

// The libsndfile reader opens the file fewer times than these wait for
#if !defined(SFIZZ_USE_SNDFILE)
TEST_CASE("[Synth] A sample file that goes away while it is loaded is missing")
{
    // The whole of the short one is read before anything is preloaded
    const std::string name = GENERATE("root_key_38.flac", "kick.flac");
    LosableSample sample { name };
    const std::string bytes = withoutFlacMetadata(readBytes(sample.path()));
    sfz::Synth synth;
    std::future<void> load;
    SamplePipe wavAttempt { sample.path() };
    load = std::async(std::launch::async, [&] { sample.load(synth, "loop_mode=one_shot"); });
    wavAttempt.waitForReader();
    SamplePipe flacAttempt { sample.path() };
    wavAttempt.end();
    flacAttempt.waitForReader();
    SamplePipe metadata { sample.path() };
    flacAttempt.write(bytes.substr(0, 8192)); // the reader takes no more yet, and a pipe may hold no more
    metadata.waitForReader();
    flacAttempt.end();
    fs::remove(sample.path());
    metadata.end();
    load.get();

    REQUIRE( synth.getNumRegions() == 1 );
    REQUIRE( synth.getNumPlayableRegions() == 0 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { name } );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}

TEST_CASE("[Synth] A sample file that gives nothing of the sound it announces is missing")
{
    // The whole of the short one is read, and the start of the other one
    const std::string name = GENERATE("ramp_wave.wav", "kick.wav");
    const std::string opcodes = GENERATE("loop_mode=one_shot", "direction=reverse", "oscillator=on");
    LosableSample sample { name };
    fs::resize_file(sample.path(), readBytes(sample.path()).find("data") + 8);
    sfz::Synth synth;
    sample.load(synth, opcodes);
    REQUIRE( synth.getNumPlayableRegions() == 0 );
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { name } );
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
    REQUIRE( synth.getNumActiveVoices() == 0 );
}

TEST_CASE("[Synth] A sample file that gives nothing when more of it is preloaded is missing")
{
    LosableSample sample { "kick.wav" };
    sfz::Synth synth;
    sample.prepare(synth);
    const std::string bytes = readBytes(sample.path());
    replaceFile(sample.path(), bytes.substr(0, bytes.find("data") + 8));
    SECTION("Without another load each voice counts")
    {
        synth.setPreloadSize(1024);
        LosableSample::playBlock(synth);
        LosableSample::playBlock(synth);
        REQUIRE( synth.getNumFailedSampleLoads() == 2 );
    }
    SECTION("The next load misses it")
    {
        sample.load(synth, "loop_mode=one_shot", 1024);
        REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "kick.wav" } );
    }
    replaceFile(sample.path(), bytes);
    sfz::Synth reference;
    sample.prepare(reference, 1024);
    sample.prepare(synth, 1024);
    REQUIRE( LosableSample::playToTheEnd(synth) == LosableSample::playToTheEnd(reference) );
}

TEST_CASE("[Synth] A sample file that lost all of its sound since it was preloaded is counted")
{
    LosableSample sample;
    sfz::Synth synth;
    sample.prepare(synth);

    // As large as before and with the same header, so it opens and says it has as much sound
    std::string bytes = readBytes(sample.path());
    const size_t soundSize = withoutFlacMetadata(bytes).size() - flacHeaderSize;
    bytes.replace(bytes.size() - soundSize, soundSize, soundSize, '\0');
    replaceFile(sample.path(), bytes);
    LosableSample::playBlock(synth);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}

TEST_CASE("[Synth] A sample file is missing when a read stopped short of what is preloaded of it")
{
    LosableSample sample;
    const std::string bytes = withoutFlacMetadata(readBytes(sample.path()));
    replaceFile(sample.path(), bytes);
    const fs::path second = sample.path().parent_path() / "second.wav";

    sfz::Synth synth;
    std::future<void> loading;
    SamplePipe lookAtSecond { second };
    loading = std::async(std::launch::async, [&] {
        synth.setPreloadSize(30000);
        synth.loadSfzString(sample.path().parent_path() / "losable.sfz",
            "<region> sample=kick.flac\n<region> sample=second.wav");
    });

    // The first file has been looked at by now, and is preloaded after the second one was
    lookAtSecond.waitForReader();
    SamplePipe wavAttempt { sample.path() };
    fs::remove(second);
    lookAtSecond.end();
    wavAttempt.waitForReader();
    SamplePipe flacAttempt { sample.path() };
    wavAttempt.end();
    flacAttempt.waitForReader();
    replaceFile(sample.path(), bytes);
    flacAttempt.write(bytes.substr(0, bytes.size() / 4));
    flacAttempt.end();
    loading.wait();
    REQUIRE( synth.getMissingFiles() == std::vector<std::string> { "kick.flac", "second.wav" } );
    REQUIRE( synth.getNumPlayableRegions() == 0 );

    sfz::Synth reference;
    sample.prepare(reference);
    sample.prepare(synth);
    REQUIRE( LosableSample::playToTheEnd(synth) == LosableSample::playToTheEnd(reference) );
}

TEST_CASE("[Synth] A read that fails once is not taken for a file that ends early every time")
{
    LosableSample sample;
    const std::string bytes = withoutFlacMetadata(readBytes(sample.path()));
    replaceFile(sample.path(), bytes);
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    sample.prepare(synth);
    SamplePipe wavAttempt { sample.path() };
    synth.noteOn(0, 60, 127);
    wavAttempt.waitForReader();
    SamplePipe flacAttempt { sample.path() };
    wavAttempt.end();
    flacAttempt.waitForReader();
    SECTION("It gave a part of the file, and the file is whole")
    {
        flacAttempt.write(bytes.substr(0, bytes.size() / 2));
        replaceFile(sample.path(), bytes);
    }
    SECTION("It gave nothing, and the file does not open again")
    {
        flacAttempt.write(bytes.substr(0, flacHeaderSize));
        replaceFile(sample.path(), std::string(bytes.size(), 'x'));
    }
    flacAttempt.end();

    sfz::AudioBuffer<float> buffer { 2, LosableSample::blockSize };
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );

    replaceFile(sample.path(), bytes);
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == 1 );
}
#endif

TEST_CASE("[Synth] A failed read is counted for every voice that waited for it")
{
    LosableSample sample;
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    sfz::Synth synth;
    sample.prepare(synth);
    SamplePipe pipe { sample.path() };
    for (int voice = 0; voice < 3; ++voice)
        synth.noteOn(0, 60, 127);
    pipe.waitForReader();

    // Leaves the jobs of the other voices the time to find the file loading
    int timesAsked { 0 };
    synth.setFreeWheelingInterrupt([](void* data) { return ++*static_cast<int*>(data) == 3; }, &timesAsked);
    sfz::AudioBuffer<float> buffer { 2, LosableSample::blockSize };
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumFailedSampleLoads() == 0 );
    synth.setFreeWheelingInterrupt(nullptr, nullptr);

    unsigned numFailed { 3 };
    SECTION("It did not open")
    {
        fs::remove(sample.path());
    }
    SECTION("It ended early")
    {
        replaceFile(sample.path(), readBytes(fs::current_path() / "tests/TestFiles/root_key_38.flac"));
    }
    SECTION("It was whole after all")
    {
        replaceFile(sample.path(), readBytes(fs::current_path() / "tests/TestFiles/kick.flac"));
        numFailed = 0;
    }
    pipe.end();
    synth.renderBlock(buffer);
    REQUIRE( synth.getNumFailedSampleLoads() == numFailed );

    sample.putBack();
    REQUIRE( LosableSample::playToTheEnd(synth) == expected );
    REQUIRE( synth.getNumFailedSampleLoads() == numFailed );
}

TEST_CASE("[Synth] What a failed read left of a sample is counted for every voice that gets it")
{
    LosableSample sample;
    sfz::Synth reference;
    sample.prepare(reference);
    const auto expected = LosableSample::playToTheEnd(reference);

    fs::resize_file(sample.path(), fs::file_size(sample.path()) / 2);
    sfz::Synth synth;
    sample.prepare(synth);

    SECTION("A file that ends early every time")
    {
        LosableSample::playBlock(synth);
        LosableSample::playBlock(synth);
        REQUIRE( synth.getNumFailedSampleLoads() == 0 );
    }
    SECTION("A file that cannot be read to its end")
    {
        {
            // The file opens and stops short, and the attempt to read it to its end does not get to open it
            OneMoreFile limit;
            LosableSample::playBlock(synth);
        }
        REQUIRE( synth.getNumFailedSampleLoads() == 1 );

        // The first voice still plays what there is, and the second one shares it
        LosableSample::playBlock(synth);
        REQUIRE( synth.getNumFailedSampleLoads() == 2 );

        // Once no voice does, a file that is back in place is read again
        sample.putBack();
        REQUIRE( LosableSample::playToTheEnd(synth) == expected );
        REQUIRE( synth.getNumFailedSampleLoads() == 2 );
    }
}

namespace {
// A sample on a drive that stops answering once the start of the file is preloaded. Until then the
// file is a normal one. While it is stuck a named pipe has its place, and reading that blocks.
class StuckSample {
public:
    explicit StuckSample(const fs::path& original)
        : original_(original)
        , directory_(fs::temp_directory_path() / ("sfizz_stuck_sample_" + std::to_string(getpid())))
    {
        fs::create_directories(directory_);
        fs::copy_file(original_, path(), fs::copy_options::overwrite_existing);
    }
    ~StuckSample()
    {
        release();
        std::error_code ec;
        fs::remove_all(directory_, ec);
    }
    fs::path path() const { return directory_ / original_.filename(); }
    bool block()
    {
        fs::remove(path());
        if (mkfifo(path().c_str(), 0600) != 0)
            return false;
        // As long as this end is open a reader gets neither data nor the end of the file
        pipe_ = open(path().c_str(), O_RDWR);
        return pipe_ >= 0;
    }
    void release()
    {
        if (pipe_ < 0)
            return;
        // The reader takes the pipe for an empty file, which is no WAV file, and opens the path again
        // to try the next format. The real file has to be there by then, and cannot be a WAV file.
        const fs::path copy = directory_ / "copy";
        fs::copy_file(original_, copy);
        fs::rename(copy, path());
        close(pipe_);
        pipe_ = -1;
    }

private:
    fs::path original_;
    fs::path directory_;
    int pipe_ { -1 };
};
}

TEST_CASE("[Synth] The wait for samples when freewheeling can be interrupted")
{
    constexpr int blockSize { 1024 };
    const auto prepare = [](sfz::Synth& synth, const fs::path& sample) {
        synth.enableFreeWheeling();
        synth.setSampleRate(44100);
        synth.setSamplesPerBlock(blockSize);
        synth.setPreloadSize(256);
        synth.loadSfzString(sample.parent_path() / "interrupt.sfz",
            "<region> loop_mode=one_shot sample=" + sample.filename().string());
        REQUIRE( synth.getNumPreloadedSamples() == 1 );
    };
    const auto play = [](sfz::Synth& synth) {
        std::vector<float> output;
        sfz::AudioBuffer<float> buffer { 2, blockSize };
        synth.noteOn(0, 60, 127);
        for (int block = 0; block < 10; ++block) {
            synth.renderBlock(buffer);
            const auto left = buffer.getConstSpan(0);
            output.insert(output.end(), left.begin(), left.end());
        }
        return output;
    };

    const fs::path original = fs::current_path() / "tests/TestFiles/kick.flac";
    sfz::Synth synth;
    StuckSample sample { original }; // after the synth, which cannot go while its file is stuck
    prepare(synth, sample.path());
    REQUIRE( sample.block() );

    std::atomic<int> timesAsked { 0 };
    synth.setFreeWheelingInterrupt(
        [](void* data) { return ++*static_cast<std::atomic<int>*>(data) == 3; }, &timesAsked);

    sfz::AudioBuffer<float> buffer { 2, blockSize };
    const auto render = [&] { synth.renderBlock(buffer); };
    synth.noteOn(0, 60, 127);
    auto interrupted = std::async(std::launch::async, render);
    const auto interruptedStatus = interrupted.wait_for(std::chrono::seconds(30));
    if (interruptedStatus != std::future_status::ready)
        sample.release();
    interrupted.get();
    REQUIRE( interruptedStatus == std::future_status::ready );
    REQUIRE( timesAsked == 3 );

    // The file is still being read, and the next wait has to know that
    synth.setFreeWheelingInterrupt(nullptr, nullptr);
    auto uninterrupted = std::async(std::launch::async, render);
    const auto uninterruptedStatus = uninterrupted.wait_for(std::chrono::milliseconds(200));
    sample.release();
    uninterrupted.get();
    REQUIRE( uninterruptedStatus == std::future_status::timeout );

    // Nothing is lost for later notes, and a function that does not interrupt changes nothing
    synth.allSoundOff();
    synth.setFreeWheelingInterrupt([](void*) { return false; }, nullptr);
    sfz::Synth reference;
    prepare(reference, original);
    REQUIRE( play(synth) == play(reference) );
}
#endif
