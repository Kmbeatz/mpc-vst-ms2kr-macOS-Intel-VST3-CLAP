#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <juce_dsp/juce_dsp.h>
#include <set>
#include "core/ms2000_runner.h"
#include "core/h8s2350_emulator.h"
#include "core/lcd_gui.h"
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace MS2000;

static const char* kVrNames[32] = {
    "ATTACK", "DECAY", "SUSTAIN", "RELEASE", "ATTACK", "DECAY", "SUSTAIN", "RELEASE",
    "FREQ", "DEPTH", "FREQ", "DEPTH", "SPEED", "DEPTH", "PATCH 1", "PATCH 2",
    "CTRL 1", "SEMITONE", "TUNE", "NOISE", "OSC 1", "OSC 2", "NOISE", "PORTA",
    "CUTOFF", "RESONANCE", "KBD TRK", "EG INT", "LEVEL", "TEMPO", "GATE", "PAN"
};
static const uint8_t kVrCC[32] = {
    23, 25, 27, 28, 73, 75, 70, 72, 24, 0,  26, 0,  12, 13, 29, 30,
    14, 18, 19, 0,  20, 21, 22, 5,  74, 71, 85, 79, 7,  0,  0,  10
};
// Byte-Offsets im 254-Byte MS2000 Program-Dump (-1 = nicht direkt 1:1 gemappt)
static const int kPatchByteOffset[32] = {
    55, 56, 57, 58,  60, 61, 62, 63,
    66, -1, 70, -1,  92, 93, -1, -1,
    33, 32, 39, -1,  45, 46, 47, 43,
    50, 51, 53, 52,  89, -1, -1, -1
};
struct PanelBtnDef { const char* label; uint8_t col; uint8_t row; bool isRed; };
static const PanelBtnDef kPanelBtns[24] = {
    { "PAGE", 0, 2, false }, { "PATCH SRC", 0, 3, false }, { "<", 2, 0, false }, { ">", 2, 1, false },
    { "YES/+", 1, 6, false }, { "NO/-", 1, 7, false }, { "EDIT", 2, 5, true }, { "GLOBAL", 2, 2, false },
    { "EXIT", 0, 0, false }, { "WRITE", 0, 1, true }, { "BANK +", 2, 3, false }, { "BANK -", 2, 4, false },
    { "ARP ON", 1, 0, true }, { "LATCH", 0, 7, false }, { "TYPE", 0, 5, false }, { "RANGE", 0, 6, false },
    { "OSC1 WV", 3, 3, false }, { "OSC2 WV", 3, 4, false }, { "OSC MOD", 3, 5, false }, { "FLT TYPE", 1, 3, false },
    { "LFO 1", 1, 4, false }, { "LFO 2", 1, 5, false }, { "SEQ ON", 3, 2, true }, { "SEQ REC", 3, 1, true }
};
static std::vector<uint8_t> decode7(const uint8_t* enc, size_t encLen, size_t maxOut) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i < encLen && out.size() < maxOut; i += 8) {
        uint8_t hi = enc[i];
        for (size_t j = 0; j < 7 && (i + 1 + j) < encLen && out.size() < maxOut; ++j)
            out.push_back((enc[i + 1 + j] & 0x7F) | (((hi >> j) & 1) << 7));
    }
    return out;
}
static std::vector<uint8_t> makeProgramSyx(const uint8_t* raw254) {
    std::vector<uint8_t> syx = { 0xF0, 0x42, 0x30, 0x58, 0x40 };
    for (size_t i = 0; i < 254; i += 7) {
        uint8_t hi = 0;
        for (size_t j = 0; j < 7 && (i + j) < 254; ++j) hi |= ((raw254[i + j] >> 7) & 1) << j;
        syx.push_back(hi);
        for (size_t j = 0; j < 7 && (i + j) < 254; ++j) syx.push_back(raw254[i + j] & 0x7F);
    }
    syx.push_back(0xF7);
    return syx;
}
class MS2KRProcessor : public juce::AudioProcessor, public juce::AudioProcessorParameter::Listener {
public:
    MS2KRProcessor() : AudioProcessor(BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        for (int i = 0; i < (int)VR::VR_COUNT; ++i) {
            auto* p = new juce::AudioParameterFloat(
                juce::ParameterID("vr_" + juce::String(i), 1),
                kVrNames[i],
                juce::NormalisableRange<float>(0.0f, 1.0f, 0.001f),
                (i == 28) ? 0.9f : 0.5f,
                juce::AudioParameterFloatAttributes().withStringFromValueFunction([](float v, int) {
                    return juce::String((int)std::lround(v * 127.0f));
                })
            );
            p->addListener(this); addParameter(p); vrParams.push_back(p); learnedCC[i].store(-1); uiKnobTarget[i].store(p->get());
        }
        pitchParam = new juce::AudioParameterFloat(juce::ParameterID("pitch_bend", 1), "PITCH BEND", 0.0f, 1.0f, 0.5f); addParameter(pitchParam);
        modParam = new juce::AudioParameterFloat(juce::ParameterID("mod_wheel", 1), "MOD WHEEL", 0.0f, 1.0f, 0.0f); addParameter(modParam);
        fxDriveParam = new juce::AudioParameterFloat(juce::ParameterID("fx_drive", 1), "FX DRIVE", 0.0f, 1.0f, 0.15f); addParameter(fxDriveParam);
        fxSubParam = new juce::AudioParameterFloat(juce::ParameterID("fx_sub", 1), "FX SUB BASS", 0.0f, 1.0f, 0.20f); addParameter(fxSubParam);
        fxChorusParam = new juce::AudioParameterFloat(juce::ParameterID("fx_chorus", 1), "FX CHORUS", 0.0f, 1.0f, 0.25f); addParameter(fxChorusParam);
        fxDelayParam = new juce::AudioParameterFloat(juce::ParameterID("fx_delay", 1), "FX DELAY", 0.0f, 1.0f, 0.20f); addParameter(fxDelayParam);
        fxReverbParam = new juce::AudioParameterFloat(juce::ParameterID("fx_reverb", 1), "FX REVERB", 0.0f, 1.0f, 0.30f); addParameter(fxReverbParam);
        fxTremParam = new juce::AudioParameterFloat(juce::ParameterID("fx_tremolo", 1), "FX TREMOLO", 0.0f, 1.0f, 0.0f); addParameter(fxTremParam);
        fxCrushParam = new juce::AudioParameterFloat(juce::ParameterID("fx_crush", 1), "FX BITCRUSH", 0.0f, 1.0f, 0.0f); addParameter(fxCrushParam);
        fxWideParam = new juce::AudioParameterFloat(juce::ParameterID("fx_wide", 1), "FX STEREO WIDE", 0.0f, 1.0f, 0.5f); addParameter(fxWideParam);
        loadMidiMap(); fxUnisonParam = new juce::AudioParameterFloat(juce::ParameterID("fx_unison", 1), "FX UNISON FAT", 0.0f, 1.0f, 0.0f); addParameter(fxUnisonParam);
        macroBuildParam = new juce::AudioParameterFloat(juce::ParameterID("macro_buildup", 1), "MACRO 1 BUILDUP", 0.0f, 1.0f, 0.0f); addParameter(macroBuildParam);
        macroSpaceParam = new juce::AudioParameterFloat(juce::ParameterID("macro_space", 1), "MACRO 2 SPACE", 0.0f, 1.0f, 0.0f); addParameter(macroSpaceParam);
        loadFactoryNames(); syncKnobsFromPatch(0); std::strcpy(lcd0, "MS2000R EMU"); std::strcpy(lcd1, "Booting...");
    }
    ~MS2KRProcessor() override { quit.store(true); if (bootThread.joinable()) bootThread.join(); if (runner) runner->stop(); }
    void syncKnobsFromPatch(int idx) {
        const auto& raw = bankData[juce::jlimit(0, 127, idx)];
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) {
            int off = kPatchByteOffset[i];
            if (off >= 0 && off < 254) {
                float norm = juce::jlimit(0.0f, 1.0f, (raw[off] & 0x7F) / 127.0f);
                suppressNextVr[i].store(true, std::memory_order_relaxed);
                vrParams[i]->setValueNotifyingHost(norm); uiKnobTarget[i].store(norm);
            }
        }
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) uiKnobTarget[i].store(vrParams[i]->get()); knobSyncRev.fetch_add(1);
    }
    void setPatchData(int idx, const uint8_t* raw254) {
        std::memcpy(bankData[idx].data(), raw254, 254); hasCustomBank = true;
        const char b[] = "ABCDEFGH"; char nm[13]{};
        for (int c = 0; c < 12; ++c) nm[c] = (raw254[c] >= 32 && raw254[c] < 127) ? (char)raw254[c] : ' ';
        juce::String clean = juce::String(nm).trim();
        juce::String code = juce::String::charToString(b[(idx / 16) & 7]) + juce::String((idx % 16) + 1).paddedLeft(48, 2);
        progNames[idx] = clean.isNotEmpty() ? (code + ": " + clean) : code;
    }
    void loadFactoryNames() {
        hasCustomBank = false; const char b[] = "ABCDEFGH";
        for (int i = 0; i < 128; ++i) progNames[i] = juce::String::charToString(b[(i / 16) & 7]) + juce::String((i % 16) + 1).paddedLeft(48, 2);
        auto flashF = getRomDirectory().getChildFile("flash.bin");
        juce::MemoryBlock mb;
        if (flashF.existsAsFile() && flashF.loadFileAsData(mb) && mb.getSize() >= 0xA0400 + 128 * 254) {
            const uint8_t* d = static_cast<const uint8_t*>(mb.getData());
            for (int i = 0; i < 128; ++i) {
                std::memcpy(bankData[i].data(), d + 0xA0400 + i * 254, 254); char nm[13]{};
                for (int c = 0; c < 12; ++c) { uint8_t ch = d[0xA0400 + i * 254 + c]; nm[c] = (ch >= 32 && ch < 127) ? (char)ch : ' '; }
                juce::String clean = juce::String(nm).trim();
                juce::String code = juce::String::charToString(b[(i / 16) & 7]) + juce::String((i % 16) + 1).paddedLeft(48, 2);
                progNames[i] = clean.isNotEmpty() ? (code + ": " + clean) : code;
            }
        }
        menuRevision.fetch_add(1);
    }
    void applyArpSettings(bool arpOn, bool latch, int type, int range, int res, int lastStep, int tempoBpm, int gatePct, int swingVal, uint8_t stepMask) { auto& raw = bankData[curProg]; int bpm = juce::jlimit(20, 240, tempoBpm); raw[92] = (uint8_t)((bpm >> 7) & 0x7F); raw[93] = (uint8_t)(bpm & 0x7F); raw[94] = (uint8_t)((arpOn ? 0x80 : 0x00) | (latch ? 0x40 : 0x00) | (juce::jlimit(0, 5, type) & 0x0F)); raw[95] = (uint8_t)(((juce::jlimit(0, 3, range) & 0x0F) << 4) | (juce::jlimit(0, 5, res) & 0x0F)); raw[96] = (uint8_t)juce::jlimit(0, 100, gatePct); raw[97] = (uint8_t)(juce::jlimit(-100, 100, swingVal) & 0xFF); raw[98] = stepMask; raw[99] = (uint8_t)juce::jlimit(1, 8, lastStep); hasCustomBank = true; if (vrParams.size() > 30) { float tN = (float)(bpm - 20) / 220.0f, gN = (float)juce::jlimit(0, 100, gatePct) / 100.0f; *vrParams[29] = tN; uiKnobTarget[29].store(tN, std::memory_order_relaxed); *vrParams[30] = gN; uiKnobTarget[30].store(gN, std::memory_order_relaxed); } if (booted.load() && runner) { auto syx = makeProgramSyx(raw.data()); runner->sendMIDIData(syx.data(), syx.size()); } statusMsg = juce::String("ARP: ") + (arpOn ? "ON" : "OFF") + " // " + juce::String(bpm) + " BPM"; }
        juce::File getRomDirectory() const {
        auto cfg = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("MS2000R/rom_path.txt");
        if (cfg.existsAsFile()) { juce::File d(cfg.loadFileAsString().trim()); if (d.getChildFile("flash.bin").existsAsFile() && d.getChildFile("boot-362.bin").existsAsFile()) return d; }
        return juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/roms");
    }
    void setCustomRomDirectory(const juce::File& dir) {
        if (!dir.getChildFile("flash.bin").existsAsFile() || !dir.getChildFile("boot-362.bin").existsAsFile()) { statusMsg = "MISSING FLASH.BIN / BOOT-362.BIN"; return; }
        auto cfg = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("MS2000R/rom_path.txt");
        cfg.getParentDirectory().createDirectory(); cfg.replaceWithText(dir.getFullPathName()); loadFactoryNames();
        if (!booted.load()) { started.store(false); prepareToPlay(hostSampleRate, 512); }
        statusMsg = "ROMS: " + dir.getFileName().toUpperCase();
    }
    void randomizeOrMutate(bool mutateOnly) {
        juce::Random rng;
        for (int i = 0; i < 28 && i < (int)vrParams.size(); ++i) {
            if (i == 17 || i == 18 || i == 23) continue;
            float nv = mutateOnly ? juce::jlimit(0.0f, 1.0f, vrParams[i]->get() + (rng.nextFloat() * 0.28f - 0.14f)) : rng.nextFloat();
            *vrParams[i] = nv; uiKnobTarget[i].store(nv, std::memory_order_relaxed);
        }
        knobSyncRev.fetch_add(1); statusMsg = mutateOnly ? "PATCH MUTATED (+/-14%)" : "RANDOM PATCH GENERATED";
    }
    void toggleABCompare() {
        if (!hasSlotB) { for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) slotAVals[i] = slotBVals[i] = vrParams[i]->get(); hasSlotB = true; activeSlotB = true; statusMsg = "STORED A -> EDITING SLOT B"; return; }
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) { if (activeSlotB) slotBVals[i] = vrParams[i]->get(); else slotAVals[i] = vrParams[i]->get(); }
        activeSlotB = !activeSlotB;
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) { float nv = activeSlotB ? slotBVals[i] : slotAVals[i]; *vrParams[i] = nv; uiKnobTarget[i].store(nv, std::memory_order_relaxed); }
        knobSyncRev.fetch_add(1); statusMsg = activeSlotB ? "COMPARE: SLOT B ACTIVE" : "COMPARE: SLOT A ACTIVE";
    }
    void applyModSeqTrack(bool seqOn, int trackIdx, const std::array<int, 16>& steps) {
        auto& raw = bankData[curProg]; raw[100] = (uint8_t)((seqOn ? 0x80 : 0x00) | (raw[100] & 0x7F));
        int baseOff = 104 + juce::jlimit(0, 2, trackIdx) * 16;
        for (int s = 0; s < 16; ++s) raw[baseOff + s] = (uint8_t)(juce::jlimit(-64, 63, steps[s]) & 0x7F);
        hasCustomBank = true;
        if (booted.load() && runner) { auto syx = makeProgramSyx(raw.data()); runner->sendMIDIData(syx.data(), syx.size()); }
        statusMsg = "MOD SEQ T" + juce::String(trackIdx + 1) + (seqOn ? " ON" : " OFF");
    }
            std::array<int, 128> ccToVr;
    void loadMidiMap() {
        auto f = getMidiMapFile(); if (!f.existsAsFile()) return;
        juce::StringArray lines; lines.addLines(f.loadFileAsString());
        for (auto& ln : lines) { int eq = ln.indexOfChar('='); if (eq > 0) { int cc = ln.substring(0, eq).getIntValue(), vr = ln.substring(eq + 1).getIntValue(); if (cc >= 0 && cc < 128 && vr >= 0 && vr < 32) ccToVr[cc] = vr; } }
    }
    void saveMidiMap() {
        juce::String out; for (int cc = 0; cc < 128; ++cc) if (ccToVr[cc] >= 0) out += juce::String(cc) + "=" + juce::String(ccToVr[cc]) + "\n";
        auto f = getMidiMapFile(); f.getParentDirectory().createDirectory(); f.replaceWithText(out);
    }
    juce::File getMidiMapFile() const { return juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/midi_map.txt"); }
    void toggleWavRecording(bool revealAfter = true) {
        if (!wavRecording.load()) {
            auto dir = juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/Recordings");
            dir.createDirectory();
            lastRecFile = dir.getNonexistentChildFile("MS2000R_" + juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S"), ".wav", true);
            if (auto fos = std::unique_ptr<juce::FileOutputStream>(lastRecFile.createOutputStream())) {
                juce::WavAudioFormat wav;
                if (auto* writer = wav.createWriterFor(fos.release(), hostSampleRate, 2, 24, {}, 0)) {
                    const juce::ScopedLock sl(recLock);
                    threadedWriter.reset(new juce::AudioFormatWriter::ThreadedWriter(writer, recThread, 32768));
                    wavRecording.store(true);
                    statusMsg = "REC WAV: RECORDING...";
                }
            }
        } else {
            wavRecording.store(false);
            { const juce::ScopedLock sl(recLock); threadedWriter.reset(); }
            statusMsg = "SAVED WAV: " + lastRecFile.getFileName().toUpperCase();
            if (revealAfter) {
                juce::File fToShow = lastRecFile;
                juce::Timer::callAfterDelay(250, [fToShow]() { if (fToShow.existsAsFile()) fToShow.revealToUser(); });
            }
        }
    }
        void exportFullBankToUserLibrary(const juce::String& bankName) {
        auto dir = getUserBanksDirectory();
        juce::String clean = bankName.trim().isNotEmpty() ? bankName.trim() : ("FullBank_" + juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S"));
        auto file = dir.getNonexistentChildFile(clean, ".syx", true);
        std::vector<uint8_t> allSyx;
        for (int i = 0; i < 128; ++i) {
            auto one = makeProgramSyx(bankData[i].data());
            allSyx.insert(allSyx.end(), one.begin(), one.end());
        }
        file.replaceWithData(allSyx.data(), allSyx.size());
        statusMsg = "BANK SAVED: " + file.getFileNameWithoutExtension().toUpperCase();
    }
    void initCleanPatch() {
        pushUndoSnapshot(); wakeDsp();
        float initVals[32] = {
            0.0f, 0.45f, 0.0f, 0.15f,   // EG1
            0.0f, 0.35f, 1.0f, 0.18f,   // EG2
            0.35f, 0.0f, 0.35f, 0.0f,   // LFO 1 & 2
            0.35f, 0.0f, 0.5f, 0.5f,    // FX & Patch Int
            0.0f, 0.5f, 0.5f, 0.0f,     // OSC 1 & 2
            0.85f, 0.0f, 0.0f, 0.0f,    // Mixer & Porta
            1.0f, 0.0f, 0.5f, 0.5f,     // Filter (Open Cutoff)
            0.85f, 0.45f, 0.75f, 0.5f   // Amp Level, Arp, Pan
        };
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) {
            *vrParams[i] = initVals[i];
            uiKnobTarget[i].store(initVals[i], std::memory_order_relaxed);
        }
        knobSyncRev.fetch_add(1);
        statusMsg = "INIT PATCH: CLEAN SAW";
    }
    void saveToUserLibrary(const juce::String& customName = {}) {
        auto dir = getUserBanksDirectory(); juce::String clean = customName.trim();
        juce::String base = clean.isNotEmpty() ? clean : ("UserPatch_" + juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S"));
        auto& raw = bankData[curProg];
        if (clean.isNotEmpty()) { juce::String p12 = clean.substring(0, 12).paddedRight(' ', 12); for (int k = 0; k < 12; ++k) raw[k] = (uint8_t)p12[k]; menuRevision.fetch_add(1); }
        auto file = dir.getNonexistentChildFile(base, ".syx", true); auto syx = makeProgramSyx(raw.data()); file.replaceWithData(syx.data(), syx.size());
        statusMsg = "SAVED: " + file.getFileNameWithoutExtension().toUpperCase();
    }
    void reloadFactoryBank() { loadFactoryNames(); setCurrentProgram(curProg); statusMsg = "FACTORY BANK ACTIVE"; }
    void exportCurrentPatchSyx(const juce::File& file) {
        std::array<uint8_t, 254> raw = bankData[curProg];
        for (int i = 0; i < 32; ++i) { int off = kPatchByteOffset[i]; if (off >= 0 && off < 254) raw[off] = (uint8_t)juce::jlimit(0, 127, (int)std::lround(vrParams[i]->get() * 127.0f)); }
        auto syx = makeProgramSyx(raw.data());
        juce::File outF = file.hasFileExtension("syx") ? file : file.withFileExtension(".syx");
        statusMsg = outF.replaceWithData(syx.data(), syx.size()) ? ("SAVED: " + outF.getFileName().toUpperCase()) : "SAVE FAILED";
    }
    void parseSysExBuffer(const uint8_t* data, size_t sz, int& loadedCount) {
        for (size_t i = 0; i < sz; ++i) {
            if (data[i] == 0xF0) {
                size_t end = i + 1; while (end < sz && data[end] != 0xF7) ++end;
                if (end < sz && data[end] == 0xF7) {
                    size_t msgLen = end - i + 1; const uint8_t* msg = data + i;
                    if (msgLen > 6 && msg[1] == 0x42 && msg[3] == 0x58) {
                        uint8_t fn = msg[4];
                        if (fn == 0x50 && msgLen > 1000) {
                            auto raw = decode7(msg + 5, msgLen - 6, 128 * 254); int count = (int)(raw.size() / 254);
                            for (int p = 0; p < count && p < 128; ++p) { setPatchData(p, raw.data() + p * 254); ++loadedCount; }
                        } else if (fn == 0x40 && msgLen > 280) {
                            auto raw = decode7(msg + 5, msgLen - 6, 254);
                            if (raw.size() >= 254) { setPatchData(curProg, raw.data()); ++loadedCount; }
                        }
                    }
                    i = end;
                }
            }
        }
    }
    juce::File getUserBanksDirectory() const { auto d = juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/UserBanks"); d.createDirectory(); return d; }
    void importSoundbankFile(const juce::File& file, bool saveCopy = true) {
        int loadedCount = 0;
        if (file.getFileExtension().equalsIgnoreCase(".mid")) {
            juce::FileInputStream fis(file); juce::MidiFile mf;
            if (fis.openedOk() && mf.readFrom(fis)) {
                std::vector<uint8_t> combined;
                for (int t = 0; t < mf.getNumTracks(); ++t) {
                    if (const auto* trk = mf.getTrack(t)) {
                        for (int e = 0; e < trk->getNumEvents(); ++e) {
                            const auto& msg = trk->getEventPointer(e)->message;
                            if (msg.isSysEx()) {
                                const uint8_t* sd = msg.getSysExData(); int sl = msg.getSysExDataSize();
                                if (sl > 0 && sd[0] == 0x42) { combined.push_back(0xF0); combined.insert(combined.end(), sd, sd + sl); if (combined.back() != 0xF7) combined.push_back(0xF7); }
                                else { combined.insert(combined.end(), sd, sd + sl); }
                            }
                        }
                    }
                }
                if (!combined.empty()) parseSysExBuffer(combined.data(), combined.size(), loadedCount);
            }
        } else {
            juce::MemoryBlock mb;
            if (!file.loadFileAsData(mb) || mb.getSize() == 0) { statusMsg = "READ ERROR"; return; }
            parseSysExBuffer(static_cast<const uint8_t*>(mb.getData()), mb.getSize(), loadedCount);
        }
        if (loadedCount > 0) { if (saveCopy) { auto dst = getUserBanksDirectory().getChildFile(file.getFileName()); if (file != dst) file.copyFileTo(dst); } menuRevision.fetch_add(1); setCurrentProgram(curProg); statusMsg = juce::String(loadedCount) + " PATCHES: " + file.getFileNameWithoutExtension().toUpperCase(); }
        else { statusMsg = "NO MS2000 SYSEX FOUND"; }
    }
    void triggerPanelSwitch(uint8_t col, uint8_t row, const char* lbl = nullptr) { wakeDsp(); if (lbl != nullptr) statusMsg = juce::String("KEY: ") + lbl;
        if (!booted.load() || !runner) return;
        runner->getEmulator().setPanelSwitch(col, row, true);
        juce::Timer::callAfterDelay(140, [this, col, row]() { if (booted.load() && runner) runner->getEmulator().setPanelSwitch(col, row, false); });
    }
    const juce::String getName() const override { return "MS2000R"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.5; }
    int getNumPrograms() override { return 128; }
    int getCurrentProgram() override { return curProg; }
    void wakeDsp() { idleSilenceSamples = 0; }
    void setCurrentProgram(int index) override {
        pushUndoSnapshot();
        if (lockArpOnPresetChange.load() && arpEngineEnabled.load() && index >= 0 && index < 128) bankData[index][105] &= ~0x80;
        wakeDsp(); curProg = juce::jlimit(0, 127, index); syncKnobsFromPatch(curProg);
        if (!booted.load() || !runner) return;
        if (hasCustomBank) { auto syx = makeProgramSyx(bankData[curProg].data()); runner->sendMIDIData(syx.data(), syx.size()); }
        else { uint8_t pc[2] = { 0xC0, (uint8_t)curProg }; runner->sendMIDIData(pc, 2); }
    }
    const juce::String getProgramName(int index) override { return progNames[juce::jlimit(0, 127, index)]; }
    void changeProgramName(int, const juce::String&) override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override { return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo(); }
    std::atomic<bool> testNoteActive{false}; int idleSilenceSamples = 0, uiPollDivider = 0; void triggerTestNote(bool on) { testNoteActive.store(on); wakeDsp(); if (booted.load() && runner) { uint8_t m[3] = { (uint8_t)(on ? 0x90 : 0x80), 60, (uint8_t)(on ? 115 : 0) }; runner->sendMIDIData(m, 3); } }
    void sendLiveWheelMidi(uint8_t status, uint8_t d1, uint8_t d2) { if (booted.load() && runner) { uint8_t m[3] = { status, d1, d2 }; runner->sendMIDIData(m, 3); } }
    void prepareToPlay(double sr, int samplesPerBlock) override { hostSampleRate = (sr > 8000.0) ? sr : 48000.0;
        juce::dsp::ProcessSpec spec{ hostSampleRate, (juce::uint32)juce::jmax(64, samplesPerBlock), 2 };
        fxChorus.prepare(spec); fxChorus.setRate(0.85f); fxChorus.setDepth(0.35f); fxChorus.setCentreDelay(7.5f); fxChorus.setFeedback(0.25f);
        fxReverb.prepare(spec);
        delayBufL.assign((size_t)(hostSampleRate * 2.0), 0.0f); delayBufR.assign((size_t)(hostSampleRate * 2.0), 0.0f); delayWritePos = 0; subStateL = subStateR = 0.0f; uniBufL.assign(4096, 0.0f); uniBufR.assign(4096, 0.0f); uniPos = 0; uniPhase = 0.0f; if (!recThread.isThreadRunning()) recThread.startThread();
        if (started.exchange(true)) return;
        auto romDir = getRomDirectory();
        auto flashF = romDir.getChildFile("flash.bin"); auto bootF = romDir.getChildFile("boot-362.bin");
        if (!flashF.existsAsFile() || !bootF.existsAsFile()) { started.store(false); statusMsg = "CLICK [ROMS] TO SELECT ROM FOLDER"; return; }
        bootThread = std::thread([this, flashF]() {
            flashF.getParentDirectory().setAsCurrentWorkingDirectory(); setenv("MS2K_MODEL", "R", 0);
            int m = cpuMode.load(); uint32_t cyc = (m == 0) ? 20000u : (m == 1 ? 32000u : 50000u);
            Ms2kConfig cfg; cfg.romPath = flashF.getFullPathName().toStdString(); cfg.sampleRate = 48000; cfg.dspThread = true; cfg.cpuCyclesPerTick = cyc; cfg.quietBoot = true; cfg.enableMidiSmokeTest = false;
            Ms2kGuiHooks hooks; hooks.logFn = [](const char*) {};
            std::lock_guard<std::mutex> lk(emuMtx); runner = std::make_unique<Ms2kRunner>(cfg, hooks);
            if (!runner->init() || !runner->startManual()) { statusMsg = "ROM INIT FAILED"; runner.reset(); return; }
            std::vector<float> tL(480), tR(480);
            for (int i = 0; i < 400 && !quit.load(); ++i) runner->render(tL.data(), tR.data(), 480, nullptr, 0);

lastVr.resize(vrParams.size());
for (size_t i = 0; i < vrParams.size(); ++i) { lastVr[i] = (uint16_t)juce::jlimit(0, 4095, (int)std::lround(vrParams[i]->get() * 4095.0f)); runner->setKnobValue((VR)i, lastVr[i]); }
booted.store(true); statusMsg = "DSP READY // 48 KHZ";
if (curProg != 0 || hasCustomBank) {
    if (hasCustomBank) { auto syx = makeProgramSyx(bankData[curProg].data()); runner->sendMIDIData(syx.data(), syx.size()); }
    else { uint8_t pc[2] = { 0xC0, (uint8_t)curProg }; runner->sendMIDIData(pc, 2); }
}
for (size_t i = 0; i < vrParams.size(); ++i) {
    uint16_t v = (uint16_t)juce::jlimit(0, 4095, (int)std::lround(vrParams[i]->get() * 4095.0f));
    lastVr[i] = v; runner->setKnobValue((VR)i, v);
}
});
}
    void parameterValueChanged(int parameterIndex, float newValue) override {
        if (parameterIndex >= 0 && parameterIndex < 32) {
            uiKnobTarget[parameterIndex].store(newValue, std::memory_order_relaxed);
            statusMsg = juce::String(kVrNames[parameterIndex]) + ": " + juce::String((int)std::lround(newValue * 127.0f));
        }
    }
    void parameterGestureChanged(int, bool) override {}
    void releaseResources() override {}
void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override {
juce::ScopedNoDenormals noDenormals; buffer.clear();
if (!booted.load()) return;
std::unique_lock<std::mutex> lk(emuMtx, std::try_to_lock);
if (!lk.owns_lock() || !runner) return;
keyboardState.processNextMidiBuffer(midiMessages, 0, buffer.getNumSamples(), true);
    juce::MidiBuffer incomingMidi;
    incomingMidi.addEvents(midiMessages, 0, buffer.getNumSamples(), 0);
    {
        const juce::ScopedLock sl(guiMidiLock);
        if (!guiMidiQueue.isEmpty()) { incomingMidi.addEvents(guiMidiQueue, 0, buffer.getNumSamples(), 0); guiMidiQueue.clear(); }
    }
    juce::MidiBuffer routedMidi;
    if (arpPanicAllNotes.exchange(false) && arpPlayingNote >= 0) {
        routedMidi.addEvent(juce::MidiMessage::noteOff(1, arpPlayingNote), 0);
        arpPlayingNote = -1; arpGateRemain = 0;
    }
    if (!arpEngineEnabled.load(std::memory_order_relaxed)) {
        routedMidi.addEvents(incomingMidi, 0, buffer.getNumSamples(), 0);
    } else {
        int nB = buffer.getNumSamples();
        for (const auto meta : incomingMidi) {
            const auto msg = meta.getMessage();
            if (msg.isNoteOn()) {
                int nn = msg.getNoteNumber();
                if (arpEngineLatch.load() && arpHeldNotes.empty()) arpLatchNotes.clear();
                if (std::find(arpHeldNotes.begin(), arpHeldNotes.end(), nn) == arpHeldNotes.end()) arpHeldNotes.push_back(nn);
                if (arpEngineLatch.load() && std::find(arpLatchNotes.begin(), arpLatchNotes.end(), nn) == arpLatchNotes.end()) arpLatchNotes.push_back(nn);
                if (arpHeldNotes.size() == 1 && arpPlayingNote < 0) { arpSampleAccum = 1e9; arpStepIdx = 0; arpPingPongDir = true; }
            } else if (msg.isNoteOff()) {
                int nn = msg.getNoteNumber();
                arpHeldNotes.erase(std::remove(arpHeldNotes.begin(), arpHeldNotes.end(), nn), arpHeldNotes.end());
                if (arpHeldNotes.empty() && !arpEngineLatch.load()) {
                    if (arpPlayingNote >= 0) { routedMidi.addEvent(juce::MidiMessage::noteOff(1, arpPlayingNote), meta.samplePosition); arpPlayingNote = -1; }
                    routedMidi.addEvent(juce::MidiMessage::allNotesOff(1), meta.samplePosition);
                    arpGateRemain = 0; arpSampleAccum = 0.0;
                }
            } else {
                routedMidi.addEvent(msg, meta.samplePosition);
            }
        }
        const auto& srcPool = arpEngineLatch.load() ? arpLatchNotes : arpHeldNotes;
        if (!srcPool.empty()) {
            std::vector<int> sorted = srcPool;
            std::sort(sorted.begin(), sorted.end());
            std::vector<int> pool;
            int octs = juce::jlimit(1, 8, arpEngineRange.load() + 1);
            for (int o = 0; o < octs; ++o) for (int n : sorted) if (n + o * 12 <= 127) pool.push_back(n + o * 12);
            int div = arpEngineDiv.load();
            double beatsPerStep = (div == 0) ? 0.125 : (div == 1 ? 0.25 : (div == 2 ? 0.375 : (div == 3 ? 0.5 : (div == 4 ? 0.75 : 1.0))));
            double bpmUse = (arpUseDawTempo.load() && lastDawBpm >= 20.0) ? lastDawBpm : (double)arpEngineTempo.load();
            double stepSamples = juce::jmax(128.0, (hostSampleRate * 60.0 / bpmUse) * beatsPerStep);
            int lastSt = juce::jlimit(1, 8, arpEngineLastStep.load());
            uint8_t mask = arpEngineMask.load();
            int type = arpEngineType.load();
            float gateFrac = juce::jlimit(0.10f, 0.96f, arpEngineGate.load() / 100.0f);
            float swingFrac = juce::jlimit(-0.45f, 0.45f, arpEngineSwing.load() / 200.0f);
            for (int s = 0; s < nB; ++s) {
                if (arpPlayingNote >= 0 && arpGateRemain > 0) {
                    if (--arpGateRemain == 0) { routedMidi.addEvent(juce::MidiMessage::noteOff(1, arpPlayingNote), s); arpPlayingNote = -1; }
                }
                double curTarget = stepSamples * ((arpStepIdx & 1) ? (1.0 + swingFrac) : (1.0 - swingFrac));
                arpSampleAccum += 1.0;
                if (arpSampleAccum >= curTarget) {
                    arpSampleAccum = 0.0;
                    if (arpPlayingNote >= 0) { routedMidi.addEvent(juce::MidiMessage::noteOff(1, arpPlayingNote), s); arpPlayingNote = -1; }
                    int patIdx = arpStepIdx % lastSt;
                    dawArpStep.store(patIdx, std::memory_order_relaxed);
                    if ((mask & (1 << patIdx)) != 0 && !pool.empty()) {
                        int pSz = (int)pool.size(), noteToPlay = pool[0];
                        if (type == 0) noteToPlay = pool[arpStepIdx % pSz];
                        else if (type == 1) noteToPlay = pool[(pSz - 1) - (arpStepIdx % pSz)];
                        else if (type == 2 || type == 3) {
                            int span = juce::jmax(1, pSz * 2 - 2);
                            int pos = arpStepIdx % span;
                            int idx = (pos < pSz) ? pos : (span - pos);
                            noteToPlay = pool[juce::jlimit(0, pSz - 1, idx)];
                        } else if (type == 4) noteToPlay = pool[juce::Random::getSystemRandom().nextInt(pSz)];
                        else noteToPlay = sorted[0];
                        routedMidi.addEvent(juce::MidiMessage::noteOn(1, noteToPlay, (juce::uint8)108), s);
                        arpPlayingNote = noteToPlay;
                        arpGateRemain = juce::jmax(32, (int)(curTarget * gateFrac));
                    }
                    arpStepIdx++;
                }
            }
        } else {
            dawArpStep.store(-1, std::memory_order_relaxed);
        }
    }
    if (triggerPanicFlag.exchange(false)) {
        arpHeldNotes.clear(); arpLatchNotes.clear(); arpPlayingNote = -1; arpGateRemain = 0; legatoLastNote = -1; glideCurSemi = glideTargetSemi = 0.0;
        std::fill(delayBufL.begin(), delayBufL.end(), 0.0f); std::fill(delayBufR.begin(), delayBufR.end(), 0.0f);
        std::fill(uniBufL.begin(), uniBufL.end(), 0.0f); std::fill(uniBufR.begin(), uniBufR.end(), 0.0f);
        subStateL = subStateR = 0.0f;
        routedMidi.addEvent(juce::MidiMessage::allNotesOff(1), 0);
        routedMidi.addEvent(juce::MidiMessage::allSoundOff(1), 0);
    }
    int vMode = velCurveMode.load(std::memory_order_relaxed);
    bool legOn = monoLegatoMode.load(std::memory_order_relaxed);
    if (vMode != 0 || legOn) {
        juce::MidiBuffer shapedMidi;
        for (const auto meta : routedMidi) {
            auto msg = meta.getMessage();
            if (msg.isNoteOn()) {
                float v = msg.getFloatVelocity();
                if (vMode == 1) v = std::sqrt(v);
                else if (vMode == 2) v = v * v;
                else if (vMode == 3) v = 1.0f;
                int nn = msg.getNoteNumber();
                if (legOn) {
                    if (legatoLastNote >= 0 && legatoLastNote != nn) {
                        glideCurSemi += (double)(legatoLastNote - nn);
                        shapedMidi.addEvent(juce::MidiMessage::noteOff(1, legatoLastNote), meta.samplePosition);
                    }
                    legatoLastNote = nn;
                }
                shapedMidi.addEvent(juce::MidiMessage::noteOn(msg.getChannel(), nn, juce::jlimit(0.01f, 1.0f, v)), meta.samplePosition);
            } else if (msg.isNoteOff()) {
                if (legOn && msg.getNoteNumber() == legatoLastNote) legatoLastNote = -1;
                shapedMidi.addEvent(msg, meta.samplePosition);
            } else shapedMidi.addEvent(msg, meta.samplePosition);
        }
        routedMidi.swapWith(shapedMidi);
    }
    if (legOn && std::abs(glideCurSemi) > 0.001) {
        double gMs = juce::jmax(5.0, (double)glideTimeMs.load(std::memory_order_relaxed));
        double stepDec = (buffer.getNumSamples() / hostSampleRate) * (1000.0 / gMs) * 12.0;
        if (glideCurSemi > 0.0) glideCurSemi = juce::jmax(0.0, glideCurSemi - stepDec);
        else glideCurSemi = juce::jmin(0.0, glideCurSemi + stepDec);
        int pb14 = juce::jlimit(0, 16383, 8192 + (int)std::lround((glideCurSemi / 2.0) * 8191.0));
        routedMidi.addEvent(juce::MidiMessage::pitchWheel(1, pb14), 0);
    }
for (const auto m : routedMidi) {
const auto msg = m.getMessage();
if (msg.isController()) {
int cc = msg.getControllerNumber(); float val = msg.getControllerValue() / 127.0f;
int target = learnTargetVr.load(std::memory_order_relaxed);
if (midiLearnActive.load(std::memory_order_relaxed) && target >= 0 && target < 32) {
learnedCC[target].store(cc, std::memory_order_relaxed); midiLearnActive.store(false, std::memory_order_relaxed);
statusMsg = juce::String(kVrNames[target]) + " -> CC #" + juce::String(cc);
}
for (int i = 0; i < 32; ++i) {
if (learnedCC[i].load(std::memory_order_relaxed) == cc || (learnedCC[i].load(std::memory_order_relaxed) <= 0 && kVrCC[i] == cc)) { uiKnobTarget[i].store(val, std::memory_order_relaxed); uint16_t v12 = (uint16_t)juce::jlimit(0, 4095, (int)std::lround(val * 4095.0f)); lastVr[i] = v12; runner->setKnobValue((VR)i, v12); statusMsg = "MIDI CC #" + juce::String(cc) + " -> " + juce::String(kVrNames[i]); }
}
}
}
std::vector<Ms2kRunner::MidiEv> evs;
if (pitchParam != nullptr) {
    int pb = juce::jlimit(0, 16383, (int)std::lround(pitchParam->get() * 16383.0f));
    if (pb != lastPb14) { lastPb14 = pb; Ms2kRunner::MidiEv pe{}; pe.frame = 0; pe.len = 3; pe.data[0] = 0xE0; pe.data[1] = (uint8_t)(pb & 0x7F); pe.data[2] = (uint8_t)((pb >> 7) & 0x7F); evs.push_back(pe); }
}
if (modParam != nullptr) {
    uint8_t mv = (uint8_t)juce::jlimit(0, 127, (int)std::lround(modParam->get() * 127.0f));
    if (mv != lastMod7) { lastMod7 = mv; Ms2kRunner::MidiEv me{}; me.frame = 0; me.len = 3; me.data[0] = 0xB0; me.data[1] = 1; me.data[2] = mv; evs.push_back(me); }
}

if (auto* ph = getPlayHead()) {
            if (auto pos2 = ph->getPosition()) {
                if (!arpEngineEnabled.load(std::memory_order_relaxed)) dawArpStep.store(-1, std::memory_order_relaxed);
            }
    if (auto pos = ph->getPosition()) {
        bool playing = pos->getIsPlaying();
        if (playing && !wasPlaying) {
            Ms2kRunner::MidiEv st{}; st.frame = 0; st.len = 1; st.data[0] = 0xFA; evs.push_back(st);
            clockPhaseSamples = 0.0;
        } else if (!playing && wasPlaying) {
            Ms2kRunner::MidiEv sp{}; sp.frame = 0; sp.len = 1; sp.data[0] = 0xFC; evs.push_back(sp);
        }
        wasPlaying = playing;
        double bpm = juce::jlimit(20.0, 240.0, pos->getBpm().orFallback(120.0));
        if (std::abs(bpm - lastDawBpm) > 0.1) {
            lastDawBpm = bpm;
            if (vrParams.size() > 29) { float tN = (float)(bpm - 20.0) / 220.0f; *vrParams[29] = tN; uiKnobTarget[29].store(tN, std::memory_order_relaxed); }
        }
        if (playing) {
            double samplesPerTick = (hostSampleRate * 60.0) / (bpm * 24.0);
            int numSamples = buffer.getNumSamples();
            while (clockPhaseSamples < (double)numSamples) {
                uint32_t fr = (uint32_t)juce::jlimit(0, juce::jmax(0, numSamples - 1), (int)std::llround(clockPhaseSamples));
                Ms2kRunner::MidiEv ck{}; ck.frame = fr; ck.len = 1; ck.data[0] = 0xF8; evs.push_back(ck);
                clockPhaseSamples += samplesPerTick;
            }
            clockPhaseSamples -= (double)numSamples;
        }
    }
}
for (size_t i = 0; i < vrParams.size(); ++i) {
uint16_t v = (uint16_t)juce::jlimit(0, 4095, (int)std::lround(vrParams[i]->get() * 4095.0f));
if (suppressNextVr[i].exchange(false, std::memory_order_relaxed)) { lastVr[i] = v; runner->setKnobValue((VR)i, v); uiKnobTarget[i].store(vrParams[i]->get(), std::memory_order_relaxed); continue; }
if (v != lastVr[i]) {
lastVr[i] = v; runner->setKnobValue((VR)i, v); uiKnobTarget[i].store(vrParams[i]->get(), std::memory_order_relaxed);
if (kVrCC[i] != 0) { Ms2kRunner::MidiEv ccEv{}; ccEv.frame = 0; ccEv.len = 3; ccEv.data[0] = 0xB0; ccEv.data[1] = kVrCC[i]; ccEv.data[2] = (uint8_t)juce::jlimit(0, 127, (int)std::lround(vrParams[i]->get() * 127.0f)); evs.push_back(ccEv); }
}
}
for (const auto m : routedMidi) {
auto d = m.getMessage().getRawData();
if (m.getMessage().getRawDataSize() > 0 && m.getMessage().getRawDataSize() <= 3) { Ms2kRunner::MidiEv e{}; e.frame = (uint32_t)m.samplePosition; e.len = (uint8_t)m.getMessage().getRawDataSize(); std::memcpy(e.data, d, e.len); evs.push_back(e); }
}
bool hasActivity = !evs.empty() || !midiMessages.isEmpty() || testNoteActive.load(std::memory_order_relaxed);
int numSmpCheck = buffer.getNumSamples();
int holdLimit = (int)(hostSampleRate * 2.5);
if (hasActivity) {
    idleSilenceSamples = 0;
}
if (!hasActivity && idleSilenceSamples > holdLimit) {
    buffer.clear();
    vuPeakL.store(0.0f, std::memory_order_relaxed); vuPeakR.store(0.0f, std::memory_order_relaxed);
    for (int k = 0; k < 64; ++k) scopeBuf[k].store(0.0f, std::memory_order_relaxed);
    return;
}
runner->render(buffer.getWritePointer(0), buffer.getWritePointer(1), (uint32_t)numSmpCheck, evs.empty() ? nullptr : evs.data(), evs.size());
if (fxEnabled.load(std::memory_order_relaxed) && fxDriveParam != nullptr) {
    int nSmp = buffer.getNumSamples();
    float* L = buffer.getWritePointer(0); float* R = buffer.getWritePointer(1);
    float drv = fxDriveParam->get(), sub = fxSubParam->get(), cho = fxChorusParam->get(), dly = fxDelayParam->get(), rev = fxReverbParam->get();
    float trm = fxTremParam ? fxTremParam->get() : 0.0f, crh = fxCrushParam ? fxCrushParam->get() : 0.0f, wid = fxWideParam ? fxWideParam->get() : 0.5f;
    double bpmUse = (lastDawBpm >= 20.0) ? lastDawBpm : 120.0;
    double tremInc = (bpmUse / 60.0) * 2.0 / hostSampleRate;
    int holdSteps = 1 + (int)(crh * 18.0f);
    float quantLevels = std::pow(2.0f, 16.0f - crh * 12.5f);
    float widthGain = wid * 2.0f;
    bool needSampleLoop = (sub > 0.005f || crh > 0.005f || drv > 0.005f || trm > 0.005f || std::abs(wid - 0.5f) > 0.01f);
    if (needSampleLoop) {
        float subAlpha = (float)(1.0 - std::exp(-2.0 * 3.14159265 * 68.0 / hostSampleRate));
        float preGain = 1.0f + drv * 3.2f;
        float norm = (drv > 0.005f) ? (1.0f / fastTanh(preGain)) : 1.0f;
        for (int i = 0; i < nSmp; ++i) {
            float sL = L[i], sR = R[i];
            if (sub > 0.005f) { subStateL += subAlpha * (sL - subStateL); subStateR += subAlpha * (sR - subStateR); sL += subStateL * (sub * 1.35f); sR += subStateR * (sub * 1.35f); }
            if (crh > 0.005f) {
                if (++crushCounter >= holdSteps) { crushCounter = 0; crushHoldL = std::round(sL * quantLevels) / quantLevels; crushHoldR = std::round(sR * quantLevels) / quantLevels; }
                sL = crushHoldL; sR = crushHoldR;
            }
            if (drv > 0.005f) { sL = fastTanh(sL * preGain) * norm; sR = fastTanh(sR * preGain) * norm; }
            if (trm > 0.005f) {
                float ph = (float)tremPhase;
                float tri = (ph < 0.5f) ? (ph * 2.0f) : (2.0f - ph * 2.0f);
                float lfo = tri * tri * (3.0f - 2.0f * tri);
                float modGain = (1.0f - trm) + trm * lfo;
                sL *= modGain; sR *= modGain;
                tremPhase += tremInc; if (tremPhase >= 1.0) tremPhase -= 1.0;
            }
            float mid = 0.5f * (sL + sR), side = 0.5f * (sL - sR) * widthGain;
            L[i] = mid + side; R[i] = mid - side;
        }
    }
    if (cho > 0.005f) {
        fxChorus.setMix(cho * 0.65f);
        juce::dsp::AudioBlock<float> blk(buffer);
        fxChorus.process(juce::dsp::ProcessContextReplacing<float>(blk));
    }
    int divIdx = delayDivMode.load(std::memory_order_relaxed);
    if (divIdx > 0 && dly > 0.005f && !delayBufL.empty()) {
        double bpmUse = (lastDawBpm >= 20.0) ? lastDawBpm : 120.0;
        int d = divIdx - 1;
        double multL = (d == 0) ? 0.25 : (d == 1 ? 0.50 : (d == 2 ? 0.75 : (d == 3 ? 1.00 : (d == 4 ? 0.6666667 : 2.00))));
        double multR = (d == 2) ? 0.50 : ((d == 3) ? 0.75 : multL * 0.75);
        double beatSec = 60.0 / bpmUse;
        size_t dSmpL = (size_t)juce::jlimit(64, (int)delayBufL.size() - 1, (int)std::llround(hostSampleRate * beatSec * multL));
        size_t dSmpR = (size_t)juce::jlimit(64, (int)delayBufR.size() - 1, (int)std::llround(hostSampleRate * beatSec * multR));
        size_t sz = delayBufL.size();
        for (int i = 0; i < nSmp; ++i) {
            size_t rL = (delayWritePos + sz - dSmpL) % sz, rR = (delayWritePos + sz - dSmpR) % sz;
            float dlL = delayBufL[rL], dlR = delayBufR[rR];
            delayBufL[delayWritePos] = L[i] + dlR * 0.42f;
            delayBufR[delayWritePos] = R[i] + dlL * 0.42f;
            L[i] += dlL * (dly * 0.55f); R[i] += dlR * (dly * 0.55f);
            delayWritePos = (delayWritePos + 1) % sz;
        }
    }
    if (rev > 0.005f) {
        juce::dsp::Reverb::Parameters rp; rp.roomSize = 0.78f; rp.damping = 0.38f; rp.wetLevel = rev * 0.48f; rp.dryLevel = 1.0f; rp.width = 1.0f;
        fxReverb.setParameters(rp);
        juce::dsp::AudioBlock<float> blk(buffer);
        fxReverb.process(juce::dsp::ProcessContextReplacing<float>(blk));
    }
    if (fxUnisonParam && fxUnisonParam->get() > 0.005f && !uniBufL.empty()) {
        float uni = fxUnisonParam->get(); size_t usz = uniBufL.size();
        for (int i = 0; i < nSmp; ++i) {
            uniBufL[uniPos] = L[i]; uniBufR[uniPos] = R[i];
            uniPhase += 0.00018f; if (uniPhase >= 1.0f) uniPhase -= 1.0f;
            float mod = 0.5f + 0.5f * std::sin(uniPhase * 6.2831853f);
            size_t d1 = (size_t)(320 + mod * 240.0f), d2 = (size_t)(520 - mod * 210.0f);
            float uL = uniBufR[(uniPos + usz - d1) % usz], uR = uniBufL[(uniPos + usz - d2) % usz];
            L[i] = L[i] * (1.0f - uni * 0.25f) + uL * (uni * 0.55f);
            R[i] = R[i] * (1.0f - uni * 0.25f) + uR * (uni * 0.55f);
            uniPos = (uniPos + 1) % usz;
        }
    }
    bool anyFxActive = needSampleLoop || (cho > 0.005f) || (divIdx > 0 && dly > 0.005f) || (rev > 0.005f) || (fxUnisonParam && fxUnisonParam->get() > 0.005f);
    if (anyFxActive) {
        for (int i = 0; i < nSmp; ++i) { L[i] = fastTanh(juce::jlimit(-2.5f, 2.5f, L[i] * 0.95f)); R[i] = fastTanh(juce::jlimit(-2.5f, 2.5f, R[i] * 0.95f)); }
    }
}
if (wavRecording.load(std::memory_order_relaxed)) {
    const juce::ScopedTryLock stl(recLock);
    if (stl.isLocked() && threadedWriter != nullptr) threadedWriter->write(buffer.getArrayOfReadPointers(), buffer.getNumSamples());
}
float peak = juce::jmax(buffer.getMagnitude(0, 0, numSmpCheck), buffer.getMagnitude(1, 0, numSmpCheck));
vuPeakL.store(buffer.getMagnitude(0, 0, numSmpCheck), std::memory_order_relaxed);
vuPeakR.store(buffer.getMagnitude(1, 0, numSmpCheck), std::memory_order_relaxed);
{
    const float* r0 = buffer.getReadPointer(0);
    int step = juce::jmax(1, numSmpCheck / 64);
    for (int k = 0; k < 64 && k * step < numSmpCheck; ++k) scopeBuf[k].store(r0[k * step], std::memory_order_relaxed);
}
if (peak > 0.00003f || hasActivity) idleSilenceSamples = 0;
else idleSilenceSamples += numSmpCheck;
if (++uiPollDivider >= 12) {
    uiPollDivider = 0;
    const auto s = runner->getLcdGuiSnapshot(); std::snprintf(lcd0, sizeof(lcd0), "%.16s", s.line0); std::snprintf(lcd1, sizeof(lcd1), "%.16s", s.line1);
    auto leds = runner->getEmulator().panelLeds();
    for (int st = 0; st < 16; ++st) { int r = 3 + (st / 8), c = st % 8; stepLedOn[st].store(leds.lit[r][c] > 0.12f, std::memory_order_relaxed); }
}
}
bool hasEditor() const override { return true; }
juce::AudioProcessorEditor* createEditor() override;
void getStateInformation(juce::MemoryBlock& d) override {
    juce::MemoryOutputStream s(d, true);
    for (auto* p : vrParams) s.writeFloat(p->get());
    for (int i = 0; i < 32; ++i) s.writeInt(learnedCC[i].load());
    s.writeInt(0x4D53324B);
    s.writeInt(curProg);
    s.writeBool(hasCustomBank);
    if (hasCustomBank) {
        for (int p = 0; p < 128; ++p) s.write(bankData[p].data(), 254);
    }
    s.writeInt(0x41525031);
    s.writeBool(arpEngineEnabled.load());
    s.writeBool(arpEngineLatch.load());
    s.writeBool(arpUseDawTempo.load());
    s.writeInt(arpEngineType.load());
    s.writeInt(arpEngineRange.load());
    s.writeInt(arpEngineDiv.load());
    s.writeInt(arpEngineLastStep.load());
    s.writeInt(arpEngineTempo.load());
    s.writeInt(arpEngineGate.load());
    s.writeInt(arpEngineSwing.load());
    s.writeByte((char)arpEngineMask.load());
}
void setStateInformation(const void* d, int sz) override {
    juce::MemoryInputStream s(d, (size_t)sz, false);
    std::vector<float> savedVr(vrParams.size(), 0.5f);
    for (size_t i = 0; i < vrParams.size(); ++i) if (s.getNumBytesRemaining() >= 4) savedVr[i] = s.readFloat();
    for (int i = 0; i < 32; ++i) if (s.getNumBytesRemaining() >= 4) learnedCC[i].store(s.readInt());
    int savedProg = curProg;
    if (s.getNumBytesRemaining() >= 9 && s.readInt() == 0x4D53324B) {
        savedProg = juce::jlimit(0, 127, s.readInt());
        bool custom = s.readBool();
        if (custom && s.getNumBytesRemaining() >= 128 * 254) {
            for (int p = 0; p < 128; ++p) {
                uint8_t buf[254]; s.read(buf, 254);
                setPatchData(p, buf);
            }
            menuRevision.fetch_add(1);
        }
    }
    setCurrentProgram(savedProg);
    for (size_t i = 0; i < vrParams.size(); ++i) {
        *vrParams[i] = savedVr[i];
        if (i < 32) uiKnobTarget[i].store(savedVr[i], std::memory_order_relaxed);
    }
    knobSyncRev.fetch_add(1);
    if (s.getNumBytesRemaining() >= 36 && s.readInt() == 0x41525031) {
        arpEngineEnabled.store(s.readBool());
        arpEngineLatch.store(s.readBool());
        arpUseDawTempo.store(s.readBool());
        arpEngineType.store(juce::jlimit(0, 5, s.readInt()));
        arpEngineRange.store(juce::jlimit(0, 7, s.readInt()));
        arpEngineDiv.store(juce::jlimit(0, 5, s.readInt()));
        arpEngineLastStep.store(juce::jlimit(1, 8, s.readInt()));
        arpEngineTempo.store(juce::jlimit(20, 240, s.readInt()));
        arpEngineGate.store(juce::jlimit(0, 100, s.readInt()));
        arpEngineSwing.store(juce::jlimit(-100, 100, s.readInt()));
        arpEngineMask.store((uint8_t)s.readByte());
        arpStateRev.fetch_add(1);
    }
}
char lcd0[20]{}, lcd1[20]{}; juce::String statusMsg{"BOOTING H8S + DSP56362..."}; std::vector<juce::AudioParameterFloat*> vrParams; juce::String progNames[128];
std::array<std::array<uint8_t, 254>, 128> bankData{}; bool hasCustomBank = false; std::atomic<int> menuRevision{1}, knobSyncRev{1}, learnTargetVr{-1};
std::atomic<bool> stepLedOn[16]{}, midiLearnActive{false}, suppressNextVr[32]{}; std::atomic<int> learnedCC[32]{}; std::atomic<float> uiKnobTarget[32]{};
private:
std::mutex emuMtx; std::unique_ptr<Ms2kRunner> runner; std::thread bootThread;
std::atomic<bool> started{false}, booted{false}, quit{false}; std::vector<uint16_t> lastVr; int lastPb14 = 8192; uint8_t lastMod7 = 0; int curProg = 0; double hostSampleRate = 48000.0; double clockPhaseSamples = 0.0; double lastDawBpm = 0.0; bool wasPlaying = false; public: juce::AudioParameterFloat* pitchParam = nullptr; juce::AudioParameterFloat* modParam = nullptr;
juce::AudioParameterFloat *fxDriveParam = nullptr, *fxSubParam = nullptr, *fxChorusParam = nullptr, *fxDelayParam = nullptr, *fxReverbParam = nullptr, *fxTremParam = nullptr, *fxCrushParam = nullptr, *fxWideParam = nullptr, *fxUnisonParam = nullptr, *macroBuildParam = nullptr, *macroSpaceParam = nullptr;
std::vector<float> uniBufL, uniBufR; size_t uniPos = 0; float uniPhase = 0.0f;
juce::TimeSliceThread recThread{"MS2K_WAV_REC"}; juce::CriticalSection recLock; std::unique_ptr<juce::AudioFormatWriter::ThreadedWriter> threadedWriter; std::atomic<bool> wavRecording{false}; juce::File lastRecFile;
double tremPhase = 0.0; int crushCounter = 0; float crushHoldL = 0.0f, crushHoldR = 0.0f;
std::atomic<bool> fxEnabled{false};
    std::atomic<bool> arpEngineEnabled{false}, arpEngineLatch{false}, arpUseDawTempo{true};
    std::atomic<int> arpEngineType{0}, arpEngineRange{0}, arpEngineDiv{1}, arpEngineLastStep{8};
    std::atomic<int> arpEngineTempo{120}, arpEngineGate{75}, arpEngineSwing{0};
    std::atomic<uint8_t> arpEngineMask{0xFF};
    std::vector<int> arpHeldNotes, arpLatchNotes;
    double arpSampleAccum = 0.0; int arpStepIdx = 0, arpPlayingNote = -1, arpGateRemain = 0; bool arpPingPongDir = true;
    void setNativeArp(bool on, bool latch, int type, int range, int div, int lastSt, int tempo, int gate, int swing, uint8_t mask) {
        bool wasOn = arpEngineEnabled.exchange(on);
        arpEngineLatch.store(latch); arpEngineType.store(type); arpEngineRange.store(range);
        arpEngineDiv.store(div); arpEngineLastStep.store(juce::jlimit(1, 8, lastSt));
        arpEngineTempo.store(tempo); arpEngineGate.store(gate); arpEngineSwing.store(swing);
        arpEngineMask.store(mask);
        if (on && !wasOn) {
            // Deaktiviere internen KORG-Firmware-Arpeggiator im aktuellen Patch, damit keine Doppel-Arps entstehen
            if ((bankData[curProg][105] & 0x80) != 0) {
                bankData[curProg][105] &= ~0x80;
                auto syx = makeProgramSyx(bankData[curProg].data());
                const juce::ScopedLock sl(guiMidiLock);
                guiMidiQueue.addEvent(juce::MidiMessage(syx.data(), (int)syx.size()), 0);
            }
        }
        if (wasOn && !on) { arpPanicAllNotes = true; arpHeldNotes.clear(); arpLatchNotes.clear(); }
        if (!latch) arpLatchNotes.clear();
        statusMsg = on ? ("ARP ON: " + juce::String(arpUseDawTempo.load() ? (int)std::lround(lastDawBpm >= 20.0 ? lastDawBpm : tempo) : tempo) + " BPM") : "ARP OFF";
    }
    std::atomic<bool> arpPanicAllNotes{false}; std::atomic<int> arpStateRev{0};
    std::atomic<int> velCurveMode{0}; // 0=Linear, 1=Soft, 2=Hard, 3=Fixed127
    std::atomic<bool> monoLegatoMode{false};
    std::atomic<int> glideTimeMs{85};
    std::atomic<bool> triggerPanicFlag{false};
    int legatoLastNote = -1; double glideCurSemi = 0.0, glideTargetSemi = 0.0;
        std::atomic<bool> lockFxOnPresetChange{false}, lockArpOnPresetChange{false};
    std::vector<std::array<float, 32>> undoStack, redoStack;
    void pushUndoSnapshot() {
        std::array<float, 32> snap{};
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) snap[i] = vrParams[i]->get();
        if (!undoStack.empty() && undoStack.back() == snap) return;
        undoStack.push_back(snap);
        if (undoStack.size() > 20) undoStack.erase(undoStack.begin());
        redoStack.clear();
    }
    void performUndo() {
        if (undoStack.empty()) { statusMsg = "UNDO: NOTHING TO UNDO"; return; }
        std::array<float, 32> cur{};
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) cur[i] = vrParams[i]->get();
        redoStack.push_back(cur);
        auto prev = undoStack.back(); undoStack.pop_back();
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) { *vrParams[i] = prev[i]; uiKnobTarget[i].store(prev[i]); }
        knobSyncRev.fetch_add(1); statusMsg = "UNDO APPLIED (" + juce::String((int)undoStack.size()) + " LEFT)";
    }
    void performRedo() {
        if (redoStack.empty()) { statusMsg = "REDO: NOTHING TO REDO"; return; }
        std::array<float, 32> cur{};
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) cur[i] = vrParams[i]->get();
        undoStack.push_back(cur);
        auto nxt = redoStack.back(); redoStack.pop_back();
        for (int i = 0; i < 32 && i < (int)vrParams.size(); ++i) { *vrParams[i] = nxt[i]; uiKnobTarget[i].store(nxt[i]); }
        knobSyncRev.fetch_add(1); statusMsg = "REDO APPLIED";
    }
    void applyMacroBuildup(float m) {
        wakeDsp();
        if (vrParams.size() > 24) { float cVal = juce::jlimit(0.0f, 1.0f, 0.35f + m * 0.65f); *vrParams[24] = cVal; uiKnobTarget[24].store(cVal); knobSyncRev.fetch_add(1); }
        if (fxDriveParam) fxDriveParam->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, m * 0.55f));
        if (fxUnisonParam) fxUnisonParam->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, m * 0.65f));
        statusMsg = "MACRO BUILDUP: " + juce::String((int)std::lround(m * 100.0f)) + "%";
    }
    void applyMacroSpace(float m) {
        wakeDsp();
        if (fxReverbParam) fxReverbParam->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, m * 0.72f));
        if (fxDelayParam) fxDelayParam->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, m * 0.55f));
        if (fxWideParam) fxWideParam->setValueNotifyingHost(juce::jlimit(0.5f, 1.0f, 0.5f + m * 0.45f));
        statusMsg = "MACRO SPACE: " + juce::String((int)std::lround(m * 100.0f)) + "%";
    }
    void triggerPanic() { triggerPanicFlag.store(true); statusMsg = "PANIC: ALL NOTES & FX CLEARED"; }
    juce::CriticalSection guiMidiLock; juce::MidiBuffer guiMidiQueue;
    void queueGuiNoteForArp(bool isOn, int note, int vel) {
        wakeDsp();
        const juce::ScopedLock sl(guiMidiLock);
        guiMidiQueue.addEvent(isOn ? juce::MidiMessage::noteOn(1, note, (juce::uint8)vel) : juce::MidiMessage::noteOff(1, note), 0);
    } std::atomic<int> dawArpStep{-1}; std::atomic<float> vuPeakL{0.0f}, vuPeakR{0.0f}; std::array<std::atomic<float>, 64> scopeBuf{}; std::atomic<int> delayDivMode{3}; std::atomic<int> cpuMode{0}; static inline float fastTanh(float x) { float x2 = x * x; return x * (27.0f + x2) / (27.0f + 9.0f * x2); }
juce::dsp::Chorus<float> fxChorus; juce::dsp::Reverb fxReverb;
std::vector<float> delayBufL, delayBufR; size_t delayWritePos = 0; float subStateL = 0.0f, subStateR = 0.0f;
double getDawBpm() const { return lastDawBpm; } juce::MidiKeyboardState keyboardState; bool hasSlotB = false, activeSlotB = false; float slotAVals[32]{}, slotBVals[32]{}; private:
};


struct MS2KTheme { const char* name; uint32_t bgTop, bgBot, panelBg, secBg, accent, knobCap, lcdBg, lcdTxt; };
static const MS2KTheme kThemes[4] = {
    { "BLUE",   0xff2c3d55, 0xff1a2433, 0xff121a26, 0x550f172a, 0xff38bdf8, 0xff3b4656, 0xff132e1a, 0xff84ff7a },
    { "DARK",   0xff18181b, 0xff09090b, 0xff121215, 0x771f1f23, 0xfff97316, 0xff27272a, 0xff231709, 0xfffbbf24 },
    { "SILVER", 0xffcbd5e1, 0xff94a3b8, 0xff334155, 0x661e293b, 0xff0ea5e9, 0xff475569, 0xffd1fae5, 0xff064e3b },
    { "NEON",   0xff2e1065, 0xff0f0722, 0xff170b33, 0x661e1b4b, 0xffe879f9, 0xff3b0764, 0xff082f49, 0xff22d3ee }
};

struct PerformanceWheel : public juce::Component {
    bool isPitch = false; float value = 0.0f; uint32_t accentCol = 0xff38bdf8;
    std::function<void(float)> onChange;
    PerformanceWheel(bool pitch) : isPitch(pitch), value(pitch ? 0.5f : 0.0f) {}
    void paint(juce::Graphics& g) override {
        auto b = getLocalBounds().toFloat().reduced(1.5f);
        g.setColour(juce::Colour(0xff060911)); g.fillRoundedRectangle(b, 6.0f);
        g.setColour(juce::Colour(0xff475569)); g.drawRoundedRectangle(b, 6.0f, 1.2f);
        auto slot = b.reduced(5.0f, 7.0f);
        g.setColour(juce::Colour(0xff020408)); g.fillRoundedRectangle(slot, 4.0f);
        auto w = slot.reduced(2.0f, 2.0f);
        juce::ColourGradient wg(juce::Colour(0xff0f172a), w.getX(), w.getY(), juce::Colour(0xff090d16), w.getX(), w.getBottom(), false);
        wg.addColour(0.28, juce::Colour(0xff334155));
        wg.addColour(0.50, juce::Colour(0xff64748b));
        wg.addColour(0.72, juce::Colour(0xff1e293b));
        g.setGradientFill(wg); g.fillRoundedRectangle(w, 3.5f);
        for (int r = 1; r < 14; ++r) {
            float ry = w.getY() + w.getHeight() * (r / 14.0f);
            g.setColour(juce::Colour(0x55000000)); g.drawLine(w.getX() + 1.5f, ry, w.getRight() - 1.5f, ry, 1.2f);
            g.setColour(juce::Colour(0x28ffffff)); g.drawLine(w.getX() + 1.5f, ry + 1.0f, w.getRight() - 1.5f, ry + 1.0f, 0.8f);
        }
        g.setColour(juce::Colour(0x44ffffff)); g.drawLine(w.getX() + 3.0f, w.getY() + 2.0f, w.getX() + 3.0f, w.getBottom() - 2.0f, 1.5f);
        float ty = w.getBottom() - value * w.getHeight();
        ty = juce::jlimit(w.getY() + 5.0f, w.getBottom() - 5.0f, ty);
        g.setColour(juce::Colour(0xcc000000)); g.fillRoundedRectangle(w.getX() - 1.0f, ty - 4.5f, w.getWidth() + 2.0f, 9.0f, 3.0f);
        g.setColour(juce::Colour(accentCol).withAlpha(0.45f)); g.fillRoundedRectangle(w.getX() - 2.0f, ty - 5.0f, w.getWidth() + 4.0f, 10.0f, 3.5f);
        g.setColour(juce::Colour(accentCol)); g.fillRoundedRectangle(w.getX(), ty - 2.5f, w.getWidth(), 5.0f, 2.0f);
        g.setColour(juce::Colours::white); g.drawLine(w.getX() + 2.0f, ty, w.getRight() - 2.0f, ty, 1.4f);
    }
    void mouseDown(const juce::MouseEvent& e) override { mouseDrag(e); }
    void mouseDrag(const juce::MouseEvent& e) override {
        auto w = getLocalBounds().toFloat().reduced(7.0f, 9.0f);
        value = juce::jlimit(0.0f, 1.0f, 1.0f - ((float)e.position.y - w.getY()) / w.getHeight());
        if (onChange) onChange(value); repaint();
    }
    void mouseUp(const juce::MouseEvent&) override {
        if (isPitch) { value = 0.5f; if (onChange) onChange(value); repaint(); }
    }
};
struct ProKeybedFrame : public juce::Component {
    uint32_t accentCol = 0xff38bdf8;
    void paint(juce::Graphics& g) override {
        auto b = getLocalBounds().toFloat();
        juce::ColourGradient chassis(juce::Colour(0xff1e293b), 0.0f, b.getY(), juce::Colour(0xff090d16), 0.0f, b.getBottom(), false);
        g.setGradientFill(chassis); g.fillRoundedRectangle(b, 6.0f);
        g.setColour(juce::Colour(0xff475569)); g.drawRoundedRectangle(b.reduced(0.5f), 6.0f, 1.2f);
        g.setColour(juce::Colour(0xff060911)); g.fillRoundedRectangle(b.getX() + 6.0f, b.getY() + 6.0f, 136.0f, b.getHeight() - 12.0f, 5.0f);
        g.setColour(juce::Colour(0xff7f1d1d)); g.fillRect(b.getX() + 148.0f, b.getY() + 5.0f, b.getWidth() - 154.0f, 4.0f);
        g.setColour(juce::Colour(accentCol).withAlpha(0.5f)); g.drawLine(b.getX() + 148.0f, b.getY() + 5.0f, b.getRight() - 6.0f, b.getY() + 5.0f, 1.0f);
    }
};
struct OneShotTooltipWindow : public juce::TooltipWindow {
    OneShotTooltipWindow(juce::Component* parent) : juce::TooltipWindow(parent, 450) {}
    juce::String lastShownTip; int showCounter = 0;
    juce::String getTipFor(juce::Component& comp) override {
        auto tip = juce::TooltipWindow::getTipFor(comp);
        if (tip.isEmpty()) { lastShownTip.clear(); showCounter = 0; return {}; }
        if (tip == lastShownTip) {
            if (++showCounter > 36) { hideTip(); return {}; }
            return tip;
        }
        lastShownTip = tip; showCounter = 0; return tip;
    }
};
struct ProArpStepPad : public juce::TextButton {
    bool isStepActive = true, isCurrentPlayhead = false;
    uint32_t accentCol = 0xff38bdf8;
    ProArpStepPad(const juce::String& t) : juce::TextButton(t) {}
    void paintButton(juce::Graphics& g, bool over, bool down) override {
        auto b = getLocalBounds().toFloat().reduced(1.5f);
        if (down) b.translate(0.0f, 1.0f);
        juce::Colour base = isStepActive ? juce::Colour(0xff0f2942) : juce::Colour(0xff0b1120);
        if (over) base = base.brighter(0.12f);
        g.setColour(base); g.fillRoundedRectangle(b, 5.0f);
        g.setColour(isCurrentPlayhead ? juce::Colours::white : (isStepActive ? juce::Colour(accentCol) : juce::Colour(0xff334155)));
        g.drawRoundedRectangle(b, 5.0f, isCurrentPlayhead ? 2.0f : 1.2f);
        auto led = b.reduced(10.0f, 6.0f).removeFromTop(6.0f);
        g.setColour(isStepActive ? juce::Colour(accentCol) : juce::Colour(0xff1e293b));
        g.fillRoundedRectangle(led, 2.5f);
        if (isStepActive) { g.setColour(juce::Colours::white.withAlpha(0.55f)); g.fillRoundedRectangle(led.reduced(3.0f, 1.5f), 1.5f); }
        g.setColour(isStepActive ? juce::Colours::white : juce::Colour(0xff64748b));
        g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
        g.drawText(getButtonText(), b.withTrimmedTop(14.0f), juce::Justification::centred);
    }
};
struct FavTileButton : public juce::TextButton { std::function<void()> onRightClick; FavTileButton(const juce::String& t) : juce::TextButton(t) {} void mouseUp(const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && onRightClick) { onRightClick(); return; } juce::TextButton::mouseUp(e); } };
struct LcdScopeAndVu : public juce::Component {
    MS2KRProcessor& proc;
    LcdScopeAndVu(MS2KRProcessor& pr) : proc(pr) { setInterceptsMouseClicks(false, false); }
    void paint(juce::Graphics& g) override {
        auto b = getLocalBounds().toFloat().reduced(2.0f);
        g.setColour(juce::Colour(0x44000000)); g.fillRoundedRectangle(b, 4.0f);
        g.setColour(juce::Colour(0x5584ff7a)); g.drawRoundedRectangle(b, 4.0f, 1.0f);
        auto vuArea = b.removeFromRight(22.0f).reduced(2.0f, 3.0f);
        float pL = juce::jlimit(0.0f, 1.0f, proc.vuPeakL.load(std::memory_order_relaxed) * 1.4f);
        float pR = juce::jlimit(0.0f, 1.0f, proc.vuPeakR.load(std::memory_order_relaxed) * 1.4f);
        auto barL = vuArea.removeFromLeft(7.0f); vuArea.removeFromLeft(3.0f); auto barR = vuArea.removeFromLeft(7.0f);
        g.setColour(juce::Colour(0x33000000)); g.fillRect(barL); g.fillRect(barR);
        g.setColour(pL > 0.88f ? juce::Colour(0xffef4444) : juce::Colour(0xff4ade80));
        g.fillRect(barL.withTop(barL.getBottom() - barL.getHeight() * pL));
        g.setColour(pR > 0.88f ? juce::Colour(0xffef4444) : juce::Colour(0xff4ade80));
        g.fillRect(barR.withTop(barR.getBottom() - barR.getHeight() * pR));
        auto sc = b.reduced(4.0f, 5.0f);
        g.setColour(juce::Colour(0x3384ff7a)); g.drawLine(sc.getX(), sc.getCentreY(), sc.getRight(), sc.getCentreY(), 1.0f);
        juce::Path wave;
        for (int i = 0; i < 64; ++i) {
            float x = sc.getX() + (sc.getWidth() * i) / 63.0f;
            float s = juce::jlimit(-1.0f, 1.0f, proc.scopeBuf[i].load(std::memory_order_relaxed) * 1.6f);
            float y = sc.getCentreY() - s * (sc.getHeight() * 0.45f);
            if (i == 0) wave.startNewSubPath(x, y); else wave.lineTo(x, y);
        }
        g.setColour(juce::Colour(0xff84ff7a)); g.strokePath(wave, juce::PathStrokeType(1.6f));
    }
};
struct ResettableFxSlider : public juce::Slider {
    double defaultVal = 0.0;
    juce::uint32 lastLeftClickMs = 0;
    ResettableFxSlider(double defV, SliderStyle st = RotaryHorizontalVerticalDrag, TextEntryBoxPosition tb = TextBoxBelow)
        : juce::Slider(st, tb), defaultVal(defV) {
        setInterceptsMouseClicks(true, false);
    }
    void mouseDown(const juce::MouseEvent& e) override {
        if (e.mods.isLeftButtonDown()) {
            auto now = juce::Time::getMillisecondCounter();
            if (e.getNumberOfClicks() >= 2 || (now - lastLeftClickMs < 450)) {
                lastLeftClickMs = 0;
                setValue(defaultVal, juce::sendNotificationSync);
                return;
            }
            lastLeftClickMs = now;
        }
        juce::Slider::mouseDown(e);
    }
};
struct ProKeyboard : public juce::MidiKeyboardComponent {
    ProKeyboard(juce::MidiKeyboardState& s) : juce::MidiKeyboardComponent(s, horizontalKeyboard) {}
    void drawWhiteNote(int n, juce::Graphics& g, juce::Rectangle<float> a, bool dn, bool ov, juce::Colour, juce::Colour) override {
        auto r = a.reduced(0.6f, 0.5f); if (dn) r.translate(0.0f, 1.5f);
        juce::ColourGradient wg(dn ? juce::Colour(0xffcbd5e1) : juce::Colour(0xfff8fafc), r.getX(), r.getY(), dn ? juce::Colour(0xff94a3b8) : juce::Colour(0xffe2e8f0), r.getX(), r.getBottom(), false);
        g.setGradientFill(wg); g.fillRoundedRectangle(r, 3.0f); g.setColour(juce::Colour(0xff64748b)); g.drawRoundedRectangle(r, 3.0f, 0.9f);
        if (n % 12 == 0) { g.setColour(juce::Colour(0xff475569)); g.setFont(juce::FontOptions(9.0f, juce::Font::bold)); g.drawText("C" + juce::String((n / 12) - 1), r.removeFromBottom(16.0f), juce::Justification::centred); }
    }
    void drawBlackNote(int, juce::Graphics& g, juce::Rectangle<float> a, bool dn, bool ov, juce::Colour) override {
        g.setColour(juce::Colour(0x66000000)); g.fillRoundedRectangle(a.translated(2.0f, 3.0f), 2.5f);
        auto r = a.reduced(0.5f, 0.0f); if (dn) r.translate(0.0f, 1.2f);
        juce::ColourGradient bg(ov ? juce::Colour(0xff334155) : juce::Colour(0xff1e293b), r.getX(), r.getY(), juce::Colour(0xff020617), r.getX(), r.getBottom(), false);
        g.setGradientFill(bg); g.fillRoundedRectangle(r, 2.5f); g.setColour(juce::Colour(0xff000000)); g.drawRoundedRectangle(r, 2.5f, 1.0f);
    }
};
struct MS2KLookAndFeel : public juce::LookAndFeel_V4 {
    int themeIdx = 0;
    mutable juce::Image knobBodyCache; mutable int cachedKnobSize = 0, cachedKnobTheme = -1;
    void drawRotarySlider(juce::Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, juce::Slider&) override {
        const auto& th = kThemes[themeIdx];
        auto b = juce::Rectangle<float>((float)x, (float)y, (float)w, (float)h).reduced(3.0f);
        float r = juce::jmin(b.getWidth(), b.getHeight()) * 0.5f, cx = b.getCentreX(), cy = b.getCentreY(), ang = a0 + pos * (a1 - a0);
        juce::Path bg; bg.addCentredArc(cx, cy, r, r, 0.0f, a0, a1, true);
        g.setColour(juce::Colour(0xff0b1120)); g.strokePath(bg, juce::PathStrokeType(3.5f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        juce::Path val; val.addCentredArc(cx, cy, r, r, 0.0f, a0, ang, true);
        g.setColour(juce::Colour(th.accent)); g.strokePath(val, juce::PathStrokeType(3.5f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        float kr = r - 4.0f;
        int imgSz = juce::jmax(16, (int)std::ceil((kr + 4.0f) * 2.0f));
        if (knobBodyCache.isNull() || cachedKnobSize != imgSz || cachedKnobTheme != themeIdx) {
            cachedKnobSize = imgSz; cachedKnobTheme = themeIdx;
            knobBodyCache = juce::Image(juce::Image::ARGB, imgSz * 2, imgSz * 2, true);
            juce::Graphics ig(knobBodyCache);
            ig.addTransform(juce::AffineTransform::scale(2.0f));
            float ic = imgSz * 0.5f;
            ig.setColour(juce::Colour(0x99000000)); ig.fillEllipse(ic - kr + 1.5f, ic - kr + 2.8f, kr * 2.0f, kr * 2.0f);
            juce::ColourGradient cg(juce::Colour(0xff475569), ic - kr * 0.5f, ic - kr * 0.7f, juce::Colour(0xff090d16), ic + kr * 0.6f, ic + kr * 0.8f, false);
            ig.setGradientFill(cg); ig.fillEllipse(ic - kr, ic - kr, kr * 2.0f, kr * 2.0f);
            ig.setColour(juce::Colour(0x44ffffff)); ig.drawEllipse(ic - kr + 0.6f, ic - kr + 0.6f, (kr - 0.6f) * 2.0f, (kr - 0.6f) * 2.0f, 1.0f);
            ig.setColour(juce::Colour(0xff64748b)); ig.drawEllipse(ic - kr, ic - kr, kr * 2.0f, kr * 2.0f, 1.1f);
            for (int k = 0; k < 24; ++k) {
                float ka = k * 0.261799f;
                ig.setColour(juce::Colour(0x33000000));
                ig.drawLine(ic + (kr - 2.2f) * std::sin(ka), ic - (kr - 2.2f) * std::cos(ka), ic + (kr - 0.4f) * std::sin(ka), ic - (kr - 0.4f) * std::cos(ka), 1.0f);
            }
            float ir = kr * 0.72f;
            ig.setColour(juce::Colour(0xff0f172a)); ig.fillEllipse(ic - ir, ic - ir, ir * 2.0f, ir * 2.0f);
            ig.setColour(juce::Colour(th.accent).withAlpha(0.35f)); ig.drawEllipse(ic - ir, ic - ir, ir * 2.0f, ir * 2.0f, 1.0f);
        }
        g.drawImage(knobBodyCache, cx - imgSz * 0.5f, cy - imgSz * 0.5f, (float)imgSz, (float)imgSz, 0, 0, imgSz * 2, imgSz * 2);
        g.setColour(juce::Colour(th.accent));
        g.drawLine(cx + (kr * 0.25f) * std::sin(ang), cy - (kr * 0.25f) * std::cos(ang), cx + (kr - 1.5f) * std::sin(ang), cy - (kr - 1.5f) * std::cos(ang), 2.6f);
        g.setColour(juce::Colours::white);
        g.fillEllipse(cx + (kr - 2.8f) * std::sin(ang) - 1.4f, cy - (kr - 2.8f) * std::cos(ang) - 1.4f, 2.8f, 2.8f);
    }
    void drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour& bg, bool over, bool down) override {
        auto r = b.getLocalBounds().toFloat().reduced(0.5f); g.setColour(down ? juce::Colour(0xffef4444) : (over ? bg.brighter(0.18f) : bg));
        g.fillRoundedRectangle(r, 3.5f); g.setColour(juce::Colour(0x6694a3b8)); g.drawRoundedRectangle(r, 3.5f, 1.0f);
    }
};
class MS2KREditor : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit MS2KREditor(MS2KRProcessor& p) : AudioProcessorEditor(&p), proc(p) {
        setLookAndFeel(&lnf);
        lcdLabel.setFont(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(), 22.0f, juce::Font::bold));
        lcdLabel.setColour(juce::Label::backgroundColourId, juce::Colour(0xff132e1a)); lcdLabel.setColour(juce::Label::textColourId, juce::Colour(0xff84ff7a)); lcdLabel.setColour(juce::Label::outlineColourId, juce::Colour(0xff09130c)); addAndMakeVisible(lcdLabel); addAndMakeVisible(lcdScopeVu);
        prevBtn.setButtonText("<"); prevBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff273549)); prevBtn.onClick = [this]() { proc.setCurrentProgram((proc.getCurrentProgram() + 127) % 128); }; addAndMakeVisible(prevBtn);
        nextBtn.setButtonText(">"); nextBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff273549)); nextBtn.onClick = [this]() { proc.setCurrentProgram((proc.getCurrentProgram() + 1) % 128); }; addAndMakeVisible(nextBtn);
        patchBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff141d2b)); patchBox.setColour(juce::ComboBox::textColourId, juce::Colour(0xfff1f5f9)); patchBox.setColour(juce::ComboBox::outlineColourId, juce::Colour(0xff475569));
        rebuildPatchMenu(); patchBox.setInterceptsMouseClicks(false, false); addAndMakeVisible(patchBox); patchBoxClickBtn.setAlpha(0.0f); patchBoxClickBtn.setTooltip("Großen Patch-Browser & Bank-Übersicht öffnen"); patchBoxClickBtn.onClick = [this]() { toggleBrowserOverlay(); }; addAndMakeVisible(patchBoxClickBtn); favQuickBtn.setButtonText("FAV"); favQuickBtn.setTooltip("Aktuellen Sound zu Favoriten hinzufuegen / entfernen"); favQuickBtn.onClick = [this]() { toggleFavorite(proc.getCurrentProgram()); if (browserPanel.isVisible()) refreshBrowserGrid(); }; addAndMakeVisible(favQuickBtn); browserBtn.setButtonText("BROWSER"); browserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7)); browserBtn.onClick = [this]() { toggleBrowserOverlay(); }; addAndMakeVisible(browserBtn);
        importBtn.setButtonText("LOAD .SYX/.MID"); importBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff1d4ed8));
        importBtn.onClick = [this]() { chooser = std::make_unique<juce::FileChooser>("MS2000 Soundbank oder Patch waehlen", juce::File::getSpecialLocation(juce::File::userMusicDirectory), "*.syx;*.mid;*.SYX;*.MID"); chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this](const juce::FileChooser& fc) { auto f = fc.getResult(); if (f.existsAsFile()) proc.importSoundbankFile(f); }); }; addAndMakeVisible(importBtn);
        saveBtn.setButtonText("SAVE .SYX"); saveBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff9333ea));
        saveBtn.onClick = [this]() { chooser = std::make_unique<juce::FileChooser>("MS2000 Patch speichern (.syx)", juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000_Patch.syx"), "*.syx"); chooser->launchAsync(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting, [this](const juce::FileChooser& fc) { auto f = fc.getResult(); if (f != juce::File()) proc.exportCurrentPatchSyx(f); }); }; addAndMakeVisible(saveBtn);
        factoryBtn.setButtonText("FACTORY"); factoryBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155)); factoryBtn.onClick = [this]() { proc.reloadFactoryBank(); }; addAndMakeVisible(factoryBtn);
        arpEditBtn.setButtonText("ARP"); arpEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); arpEditBtn.onClick = [this]() { toggleArpOverlay(); }; addAndMakeVisible(arpEditBtn);         mutateBtn.setButtonText("MUT"); mutateBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff4338ca)); mutateBtn.onClick = [this]() { proc.pushUndoSnapshot(); proc.randomizeOrMutate(true); }; addAndMakeVisible(mutateBtn);
        rndBtn.setButtonText("RND"); rndBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff6d28d9)); rndBtn.onClick = [this]() { proc.pushUndoSnapshot(); proc.randomizeOrMutate(false); }; addAndMakeVisible(rndBtn);
        abBtn.setButtonText("A / B"); abBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0369a1)); abBtn.onClick = [this]() { proc.toggleABCompare(); abBtn.setButtonText(proc.activeSlotB ? "SLOT B" : "SLOT A"); }; addAndMakeVisible(abBtn);
        romsBtn.setButtonText("ROM"); romsBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff475569)); romsBtn.onClick = [this]() { chooser = std::make_unique<juce::FileChooser>("Ordner mit flash.bin und boot-362.bin waehlen", proc.getRomDirectory()); chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories, [this](const juce::FileChooser& fc) { auto d = fc.getResult(); if (d.isDirectory()) proc.setCustomRomDirectory(d); }); }; addAndMakeVisible(romsBtn);
        fxRackBtn.setButtonText("FX"); fxRackBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff9333ea)); fxRackBtn.onClick = [this]() { toggleFxOverlay(); }; addAndMakeVisible(fxRackBtn); seqEditBtn.setButtonText("SEQ"); seqEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); seqEditBtn.onClick = [this]() { toggleSeqOverlay(); }; addAndMakeVisible(seqEditBtn);
        keysBtn.setButtonText("KEY"); keysBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155)); keysBtn.onClick = [this]() { toggleKeyboard(); }; addAndMakeVisible(keysBtn);
        compactToggleBtn.setButtonText("MIN"); compactToggleBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155)); compactToggleBtn.setTooltip("Kompakt-Modus ein-/ausklappen (Nur Preset- & Bank-Leiste)"); compactToggleBtn.onClick = [this]() { setCompactPresetMode(!compactPresetMode); }; addAndMakeVisible(compactToggleBtn); recWavBtn.setButtonText("REC"); recWavBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff991b1b)); recWavBtn.setTooltip("Audio direkt als 24-Bit WAV aufnehmen & im Finder zeigen"); recWavBtn.onClick = [this]() { proc.toggleWavRecording(true); }; addAndMakeVisible(recWavBtn); panicBtn.setButtonText("!"); panicBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xffb91c1c)); panicBtn.setTooltip("PANIC: Alle Noten & FX-Fahnen sofort stoppen (NI Style)"); panicBtn.onClick = [this]() { proc.triggerPanic(); }; addAndMakeVisible(panicBtn); learnBtn.setButtonText("MIDI LEARN"); learnBtn.onClick = [this]() { bool nxt = !proc.midiLearnActive.load(); proc.midiLearnActive.store(nxt); proc.statusMsg = nxt ? "KNOB + MIDI CC BEWEGEN..." : "MIDI LEARN AUS"; }; addAndMakeVisible(learnBtn);
        zoomBox.addItem("75%", 1); zoomBox.addItem("100%", 2); zoomBox.addItem("125%", 3); zoomBox.setSelectedId(2, juce::dontSendNotification); zoomBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff1e293b)); zoomBox.setColour(juce::ComboBox::textColourId, juce::Colours::white);
        zoomBox.onChange = [this]() { float sc = zoomBox.getSelectedId() == 1 ? 0.75f : (zoomBox.getSelectedId() == 3 ? 1.25f : 1.0f); setSize((int)std::lround(980.0f * sc), (int)std::lround(740.0f * sc)); }; // zoomBox hidden
        const char banks[] = "ABCDEFGH";
        for (int b = 0; b < 8; ++b) { auto* btn = new juce::TextButton(juce::String::charToString(banks[b])); btn->onClick = [this, b]() { proc.setCurrentProgram(b * 16 + (proc.getCurrentProgram() % 16)); }; addAndMakeVisible(btn); bankBtns.add(btn); }
        testBtn.setButtonText("AUDITION"); testBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); testBtn.onStateChange = [this]() { proc.triggerTestNote(testBtn.isDown()); }; addAndMakeVisible(testBtn);
        for (int i = 0; i < 24; ++i) { auto* btn = new juce::TextButton(kPanelBtns[i].label); btn->setColour(juce::TextButton::buttonColourId, kPanelBtns[i].isRed ? juce::Colour(0xff4c1d24) : juce::Colour(0xff263345)); uint8_t col = kPanelBtns[i].col, row = kPanelBtns[i].row; btn->onClick = [this, col, row, i]() { proc.triggerPanelSwitch(col, row, kPanelBtns[i].label); }; addAndMakeVisible(btn); panelBtns.add(btn); }
        for (int st = 0; st < 16; ++st) { auto* btn = new juce::TextButton(juce::String(st + 1)); uint8_t col = (uint8_t)(4 + (st / 8)), row = (uint8_t)(st % 8); btn->onClick = [this, col, row]() { proc.triggerPanelSwitch(col, row); }; addAndMakeVisible(btn); stepBtns.add(btn); }
        for (int i = 0; i < (int)proc.vrParams.size(); ++i) {
            auto* param = proc.vrParams[i]; auto* s = new ResettableFxSlider(0.5, juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::NoTextBox);
            s->setRange(0.0, 1.0, 0.001); s->setValue(param->get(), juce::dontSendNotification);
            s->onDragStart = [param]() { param->beginChangeGesture(); }; s->onDragEnd = [param]() { param->endChangeGesture(); }; s->onValueChange = [this, param, s, i]() { float nv = (float)s->getValue(); int val127 = (int)std::lround(nv * 127.0f); proc.learnTargetVr.store(i); proc.uiKnobTarget[i].store(nv, std::memory_order_relaxed); proc.statusMsg = juce::String(kVrNames[i]) + ": " + juce::String(val127); activeKnobIdx = i; activeKnobHoldTicks = 35; param->setValueNotifyingHost(nv); }; addAndMakeVisible(s); sliders.add(s);
            auto* lbl = new juce::Label({}, param->getName(12)); lbl->setFont(juce::FontOptions(10.0f, juce::Font::bold)); lbl->setColour(juce::Label::textColourId, juce::Colour(0xffe2e8f0)); lbl->setJustificationType(juce::Justification::centred); addAndMakeVisible(lbl); labels.add(lbl);
        }
        initArpPanel(); initSeqPanel(); initBrowserPanel(); initFxPanel();
        pitchWheel.onChange = [this](float v) { int pb = juce::jlimit(0, 16383, (int)std::lround(v * 16383.0f)); proc.sendLiveWheelMidi(0xE0, (uint8_t)(pb & 0x7F), (uint8_t)((pb >> 7) & 0x7F)); if (proc.pitchParam) { proc.pitchParam->beginChangeGesture(); proc.pitchParam->setValueNotifyingHost(v); proc.pitchParam->endChangeGesture(); } proc.statusMsg = "PITCH: " + juce::String(pb - 8192); };
        modWheel.onChange = [this](float v) { uint8_t mv = (uint8_t)juce::jlimit(0, 127, (int)std::lround(v * 127.0f)); proc.sendLiveWheelMidi(0xB0, 1, mv); if (proc.modParam) { proc.modParam->beginChangeGesture(); proc.modParam->setValueNotifyingHost(v); proc.modParam->endChangeGesture(); } proc.statusMsg = "MOD: " + juce::String(mv); };
        octDownBtn.setButtonText("OCT -"); octDownBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff1e293b)); octDownBtn.onClick = [this]() { kbBaseNote = juce::jmax(24, kbBaseNote - 12); midiKeyboard.setAvailableRange(kbBaseNote, kbBaseNote + 36); };
        octUpBtn.setButtonText("OCT +"); octUpBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff1e293b)); octUpBtn.onClick = [this]() { kbBaseNote = juce::jmin(72, kbBaseNote + 12); midiKeyboard.setAvailableRange(kbBaseNote, kbBaseNote + 36); };
        pitchLbl.setText("PITCH", juce::dontSendNotification); pitchLbl.setFont(juce::FontOptions(9.0f, juce::Font::bold)); pitchLbl.setJustificationType(juce::Justification::centred);
        modLbl.setText("MOD", juce::dontSendNotification); modLbl.setFont(juce::FontOptions(9.0f, juce::Font::bold)); modLbl.setJustificationType(juce::Justification::centred);
        for (int idxK = 0; idxK < 8; ++idxK) { juce::Component* arrK[8] = { &keybedFrame, &pitchWheel, &modWheel, &octDownBtn, &octUpBtn, &pitchLbl, &modLbl, &midiKeyboard }; arrK[idxK]->setVisible(false); addChildComponent(arrK[idxK]); }
        midiKeyboard.setKeyWidth(36.0f); midiKeyboard.setAvailableRange(48, 84);         themeBox.addItem("BLUE", 1); themeBox.addItem("DARK", 2); themeBox.addItem("SILVER", 3); themeBox.addItem("NEON", 4);
        int savedTh = 0;
        { auto tf = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("MS2000R/theme.txt"); if (tf.existsAsFile()) savedTh = juce::jlimit(0, 3, tf.loadFileAsString().trim().getIntValue()); }
        themeBox.setSelectedId(savedTh + 1, juce::dontSendNotification);
        themeBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff1e293b)); themeBox.setColour(juce::ComboBox::textColourId, juce::Colours::white);
        themeBox.onChange = [this]() { applyTheme(themeBox.getSelectedId() - 1); }; // themeBox hidden
        applyTheme(savedTh);
                prevBtn.setTooltip("Vorheriges Preset laden");
        nextBtn.setTooltip("Naechstes Preset laden");
        patchBox.setTooltip("Aktuelles Preset waehlen (128 Programme)");
        browserBtn.setTooltip("Patch-Browser & User-Soundbank-Bibliothek oeffnen");
        testBtn.setTooltip("Testton (Note C3) zum Vorhoeren abspielen");
        importBtn.setTooltip("KORG MS2000 .syx oder .mid Soundbank importieren & merken");
        saveBtn.setTooltip("Aktuellen Sound als .syx Datei exportieren");
        factoryBtn.setTooltip("Original MS2000R Werkspresets wiederherstellen");
        mutateBtn.setTooltip("MUTATE: Veraendert den aktuellen Klang leicht (+/-14%)");
        rndBtn.setTooltip("RANDOM: Erzeugt einen kompletten Zufalls-Sound");
        abBtn.setTooltip("A/B COMPARE: Schaltet zwischen zwei Klangvarianten um");
        romsBtn.setTooltip("ROMS: Ordner mit flash.bin und boot-362.bin auswaehlen");
        fxRackBtn.setTooltip("FX RACK: 8 Master-Effekte (Drive, Sub, Chorus, Delay, Reverb, Tremolo, Bitcrush, Wide)");
        seqEditBtn.setTooltip("SEQ EDIT: 16-Step Modulations-Sequencer (3 Spuren) bearbeiten");
        arpEditBtn.setTooltip("ARP EDIT: Arpeggiator-Muster, Tempo, Gate & Swing einstellen");
        keysBtn.setTooltip("KEYS: 3D-Klaviatur mit Pitch-Bend- und Mod-Wheel ein-/ausklappen");
        learnBtn.setTooltip("MIDI LEARN: Regler anklicken und Hardware-Controller bewegen");
        themeBox.setTooltip("Farb-Design (Theme) der Oberflaeche wechseln");
        zoomBox.setTooltip("Fenstergroesse skalieren (auch unten rechts ziehbar)");
        pitchLbl.setTooltip("PITCH BEND: Tonhoehe stufenlos ziehen (federt zurueck)");
        modLbl.setTooltip("MOD WHEEL (CC #1): Modulations-Intensitaet steuern");
        octDownBtn.setTooltip("Klaviatur eine Oktave tiefer schalten");
        octUpBtn.setTooltip("Klaviatur eine Oktave hoeher schalten");
        const char* btnTips[24] = {
            "PAGE: Zwischen Parameter-Seiten im Display blaettern",
            "PATCH SRC: Modulationsquelle im Virtual Patch waehlen",
            "< : Cursor im LCD-Display nach links bewegen",
            "> : Cursor im LCD-Display nach rechts bewegen",
            "YES/+ : Wert erhoehen oder Auswahl bestaetigen",
            "NO/- : Wert verringern oder Vorgang abbrechen",
            "EDIT: Parameter-Editiermodus aufrufen",
            "GLOBAL: Globale Synthesizer- & MIDI-Einstellungen oeffnen",
            "EXIT: Aktuelles Menue verlassen",
            "WRITE: Bearbeiteten Sound im Speicherplatz sichern",
            "BANK + : Eine Preset-Bank weiter schalten",
            "BANK - : Eine Preset-Bank zurueck schalten",
            "ARP ON: Arpeggiator ein- oder ausschalten",
            "LATCH: Arpeggio-Noten nach dem Loslassen halten",
            "TYPE: Arpeggiator-Laufrichtung (Up, Down, Alt, Random) waehlen",
            "RANGE: Oktavbereich des Arpeggiators (1-4 Oktaven) waehlen",
            "OSC1 WV: Wellenform fuer Oszillator 1 umschalten",
            "OSC2 WV: Wellenform fuer Oszillator 2 umschalten",
            "OSC MOD: Ring-Modulation / Sync zwischen OSC 1 & 2",
            "FLT TYPE: Filtertyp umschalten (12/24dB Lowpass, Bandpass, Highpass)",
            "LFO 1: Wellenform & Einstellungen fuer LFO 1 waehlen",
            "LFO 2: Wellenform & Einstellungen fuer LFO 2 waehlen",
            "SEQ ON: Modulations-Sequencer aktivieren/deaktivieren",
            "SEQ REC: Step-Aufnahme fuer Modulations-Sequencer starten"
        };
        for (int i = 0; i < panelBtns.size() && i < 24; ++i) panelBtns[i]->setTooltip(btnTips[i]);
        for (int b = 0; b < bankBtns.size(); ++b) bankBtns[b]->setTooltip("Direkt zu Bank " + juce::String::charToString("ABCDEFGH"[b]) + " wechseln");
        for (int st = 0; st < stepBtns.size(); ++st) stepBtns[st]->setTooltip("Step-Taster " + juce::String(st + 1) + " (Mod-Sequencer / Trigger)");
        const char* vrTips[32] = {
            "EG1 ATTACK: Einschwingzeit der Filter-Huellkurve",
            "EG1 DECAY: Abklingzeit der Filter-Huellkurve",
            "EG1 SUSTAIN: Haltepegel der Filter-Huellkurve",
            "EG1 RELEASE: Ausklingzeit der Filter-Huellkurve",
            "EG2 ATTACK: Einschwingzeit der Lautstaerke-Huellkurve",
            "EG2 DECAY: Abklingzeit der Lautstaerke-Huellkurve",
            "EG2 SUSTAIN: Haltepegel der Lautstaerke-Huellkurve",
            "EG2 RELEASE: Ausklingzeit der Lautstaerke-Huellkurve",
            "LFO1 FREQ: Geschwindigkeit von LFO 1",
            "LFO1 DEPTH: Modulationstiefe von LFO 1",
            "LFO2 FREQ: Geschwindigkeit von LFO 2",
            "LFO2 DEPTH: Modulationstiefe von LFO 2",
            "FX SPEED: Geschwindigkeit / Zeit des internen Effekts",
            "FX DEPTH: Effekt-Intensitaet (Chorus/Flanger/Delay)",
            "PATCH 1 INT: Modulationsstaerke Virtual Patch 1",
            "PATCH 2 INT: Modulationsstaerke Virtual Patch 2",
            "OSC1 CTRL 1: Wellenform-Modulation / Pulsbreite OSC 1",
            "OSC2 SEMITONE: Halbton-Stimmung Oszillator 2",
            "OSC2 TUNE: Feinstimmung / Detune Oszillator 2",
            "OSC2 CTRL 2: Zusatzparameter Oszillator 2",
            "MIX OSC 1: Lautstaerke von Oszillator 1",
            "MIX OSC 2: Lautstaerke von Oszillator 2",
            "MIX NOISE: Lautstaerke des Rauschgenerators",
            "PORTAMENTO: Gleitzeit (Glide) zwischen gespielten Toenen",
            "CUTOFF: Filter-Grenzfrequenz (heller / dumpfer)",
            "RESONANCE: Filter-Resonanz (Betonung der Grenzfrequenz)",
            "KBD TRACK: Tonhoehen-Abhaengigkeit des Filters",
            "EG1 INT: Einfluss der Filter-Huellkurve auf Cutoff",
            "AMP LEVEL: Gesamtlautstaerke des Programms",
            "ARP TEMPO: Geschwindigkeit des Arpeggiators",
            "ARP GATE: Notenlaenge der Arpeggiator-Schritte",
            "AMP PAN: Stereo-Panorama (Links / Mitte / Rechts)"
        };
        for (int i = 0; i < sliders.size() && i < 32; ++i) sliders[i]->setTooltip(vrTips[i]);
        cpuModeBox.addItem("CPU: ECO", 1); cpuModeBox.addItem("CPU: STD", 2); cpuModeBox.addItem("CPU: HQ", 3); cpuModeBox.setSelectedId(1, juce::dontSendNotification); cpuModeBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff1e293b)); cpuModeBox.setColour(juce::ComboBox::textColourId, juce::Colour(0xff4ade80)); cpuModeBox.onChange = [this]() { proc.cpuMode.store(cpuModeBox.getSelectedId() - 1); proc.statusMsg = "CPU MODE: " + cpuModeBox.getText(); }; // cpuModeBox hidden arpPanel.setBufferedToImage(true); seqPanel.setBufferedToImage(true); browserPanel.setBufferedToImage(true); fxPanel.setBufferedToImage(true); keybedFrame.setBufferedToImage(true);
        setResizable(true, true);
if (auto* constrainer = getConstrainer()) {
    constrainer->setFixedAspectRatio(980.0 / 740.0);
    constrainer->setSizeLimits(686, 518, 1764, 1332);
}
setSize(980, 740); resized(); startTimerHz(10);
    }
    ~MS2KREditor() override { setLookAndFeel(nullptr); }
    void initArpPanel() { arpPanel.setVisible(false); addChildComponent(arpPanel); arpTitle.setText("ARPEGGIATOR EDITOR (MS2000R)", juce::dontSendNotification); arpTitle.setFont(juce::FontOptions(15.0f, juce::Font::bold)); arpTitle.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); arpPanel.addAndMakeVisible(arpTitle); arpCloseBtn.setButtonText("X CLOSE"); arpCloseBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff7f1d1d)); arpCloseBtn.onClick = [this]() { toggleArpOverlay(); }; arpPanel.addAndMakeVisible(arpCloseBtn); arpOnToggle.setButtonText("ARP ENABLED"); arpOnToggle.setClickingTogglesState(true); arpOnToggle.onClick = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpOnToggle); arpDawSyncToggle.setButtonText("DAW BPM SYNC"); arpDawSyncToggle.setClickingTogglesState(true); arpDawSyncToggle.setToggleState(true, juce::dontSendNotification); arpDawSyncToggle.onClick = [this]() { proc.arpUseDawTempo.store(arpDawSyncToggle.getToggleState()); pushArpState(); }; arpPanel.addAndMakeVisible(arpDawSyncToggle); arpLatchToggle.setButtonText("LATCH / HOLD"); arpLatchToggle.setClickingTogglesState(true); arpLatchToggle.onClick = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpLatchToggle); const char* types[] = { "UP", "DOWN", "UP / DOWN", "PING-PONG", "RANDOM", "ROOT PULSE" }; for (int i = 0; i < 6; ++i) arpTypeBox.addItem(types[i], i + 1); arpTypeBox.setSelectedId(1, juce::dontSendNotification); arpTypeBox.onChange = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpTypeBox); const char* ranges[] = { "1 OCTAVE", "2 OCTAVES", "3 OCTAVES", "4 OCTAVES", "5 OCTAVES", "6 OCTAVES", "7 OCTAVES", "8 OCTAVES" }; for (int i = 0; i < 8; ++i) arpRangeBox.addItem(ranges[i], i + 1); arpRangeBox.setSelectedId(1, juce::dontSendNotification); arpRangeBox.onChange = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpRangeBox); const char* res[] = { "1/32", "1/16", "1/16 DOT", "1/8", "1/8 DOT", "1/4" }; for (int i = 0; i < 6; ++i) arpResBox.addItem(res[i], i + 1); arpResBox.setSelectedId(2, juce::dontSendNotification); arpResBox.onChange = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpResBox); for (int i = 1; i <= 8; ++i) arpLastStepBox.addItem("STEPS: " + juce::String(i), i); arpLastStepBox.setSelectedId(8, juce::dontSendNotification); arpLastStepBox.onChange = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(arpLastStepBox); auto mkS = [this](juce::Slider& s, double lo, double hi, double df, const char* sf) { s.setSliderStyle(juce::Slider::LinearHorizontal); s.setTextBoxStyle(juce::Slider::TextBoxRight, false, 72, 24); s.setRange(lo, hi, 1.0); s.setValue(df, juce::dontSendNotification); s.setTextValueSuffix(sf); s.onValueChange = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(s); }; mkS(arpTempoSlider, 20.0, 240.0, 120.0, " BPM"); mkS(arpGateSlider, 0.0, 100.0, 80.0, " %"); mkS(arpSwingSlider, -100.0, 100.0, 0.0, " %"); arpTempoLbl.setText("TEMPO", juce::dontSendNotification); arpPanel.addAndMakeVisible(arpTempoLbl); arpGateLbl.setText("GATE TIME", juce::dontSendNotification); arpPanel.addAndMakeVisible(arpGateLbl); arpSwingLbl.setText("SWING", juce::dontSendNotification); arpPanel.addAndMakeVisible(arpSwingLbl); arpStepsLbl.setText("ARP STEP GATE PATTERN (STEP 1 - 8)", juce::dontSendNotification); arpStepsLbl.setFont(juce::FontOptions(12.0f, juce::Font::bold)); arpStepsLbl.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); arpPanel.addAndMakeVisible(arpStepsLbl); for (int st = 0; st < 8; ++st) { auto* b = new juce::TextButton("STEP " + juce::String(st + 1)); b->setClickingTogglesState(true); b->setToggleState(true, juce::dontSendNotification); b->onClick = [this]() { pushArpState(); }; arpPanel.addAndMakeVisible(b); arpStepBtns.add(b); }     arpLockToggle.setButtonText("LOCK ARP"); arpLockToggle.setClickingTogglesState(true);
    arpLockToggle.setTooltip("Arpeggiator beim Preset-Wechsel eingefroren halten");
    arpLockToggle.onClick = [this]() {
        bool lk = arpLockToggle.getToggleState(); proc.lockArpOnPresetChange.store(lk);
        arpLockToggle.setColour(juce::TextButton::buttonColourId, lk ? juce::Colour(0xffca8a04) : juce::Colour(0xff1e293b));
        proc.statusMsg = lk ? "ARP LOCKED ON PRESET CHANGE" : "ARP UNLOCKED";
    };
    arpPanel.addAndMakeVisible(arpLockToggle);
    arpTitle.setBounds(20, 14, 380, 26); arpLockToggle.setBounds(536, 14, 106, 26); arpDawSyncToggle.setBounds(650, 14, 150, 26); arpCloseBtn.setBounds(810, 14, 90, 26); arpOnToggle.setBounds(20, 56, 140, 32); arpLatchToggle.setBounds(170, 56, 140, 32); arpTypeBox.setBounds(330, 56, 135, 32); arpRangeBox.setBounds(475, 56, 135, 32); arpResBox.setBounds(620, 56, 145, 32); arpLastStepBox.setBounds(775, 56, 125, 32); arpTempoLbl.setBounds(20, 112, 100, 26); arpTempoSlider.setBounds(125, 112, 775, 26); arpGateLbl.setBounds(20, 152, 100, 26); arpGateSlider.setBounds(125, 152, 775, 26); arpSwingLbl.setBounds(20, 192, 100, 26); arpSwingSlider.setBounds(125, 192, 775, 26); arpStepsLbl.setBounds(20, 246, 300, 22); const char* tn[] = { "ALL ON", "INVERT", "RANDOM", "SHIFT L", "SHIFT R", "OFFBEAT", "TRANCE" }; for (int t = 0; t < 7; ++t) { auto* tb = new juce::TextButton(tn[t]); tb->setColour(juce::TextButton::buttonColourId, juce::Colour(0xff1e293b)); tb->onClick = [this, t]() { applyArpTool(t); }; arpPanel.addAndMakeVisible(tb); arpToolBtns.add(tb); tb->setBounds(330 + t * 82, 242, 78, 26); } for (int st = 0; st < arpStepBtns.size(); ++st) arpStepBtns[st]->setBounds(20 + st * 111, 282, 102, 64); }
    void syncArpPanelFromPatch() { const auto& raw = proc.bankData[proc.getCurrentProgram()]; int bpm = juce::jlimit(20, 240, ((raw[92] & 0x7F) << 7) | (raw[93] & 0x7F)); arpOnToggle.setToggleState((raw[94] & 0x80) != 0, juce::dontSendNotification); arpLatchToggle.setToggleState((raw[94] & 0x40) != 0, juce::dontSendNotification); arpTypeBox.setSelectedId(juce::jlimit(0, 5, raw[94] & 0x0F) + 1, juce::dontSendNotification); arpRangeBox.setSelectedId(juce::jlimit(0, 3, (raw[95] >> 4) & 0x0F) + 1, juce::dontSendNotification); arpResBox.setSelectedId(juce::jlimit(0, 5, raw[95] & 0x0F) + 1, juce::dontSendNotification); arpLastStepBox.setSelectedId(juce::jlimit(1, 8, (int)raw[99]), juce::dontSendNotification); arpTempoSlider.setValue(bpm, juce::dontSendNotification); arpGateSlider.setValue(juce::jlimit(0, 100, (int)raw[96]), juce::dontSendNotification); arpSwingSlider.setValue(juce::jlimit(-100, 100, (int)(int8_t)raw[97]), juce::dontSendNotification); for (int st = 0; st < arpStepBtns.size(); ++st) arpStepBtns[st]->setToggleState((raw[98] & (1 << st)) != 0, juce::dontSendNotification); updateArpColors(); }
    void updateArpColors() { arpOnToggle.setColour(juce::TextButton::buttonColourId, arpOnToggle.getToggleState() ? juce::Colour(0xffdc2626) : juce::Colour(0xff1e293b)); arpLatchToggle.setColour(juce::TextButton::buttonColourId, arpLatchToggle.getToggleState() ? juce::Colour(0xff0284c7) : juce::Colour(0xff1e293b)); arpDawSyncToggle.setColour(juce::TextButton::buttonColourId, arpDawSyncToggle.getToggleState() ? juce::Colour(0xff0f766e) : juce::Colour(0xff1e293b)); for (int st = 0; st < arpStepBtns.size(); ++st) arpStepBtns[st]->setColour(juce::TextButton::buttonColourId, arpStepBtns[st]->getToggleState() ? juce::Colour(0xff0f766e) : juce::Colour(0xff1e293b)); }
    void pushArpState() { updateArpColors(); uint8_t mask = 0; for (int st = 0; st < arpStepBtns.size(); ++st) if (arpStepBtns[st]->getToggleState()) mask |= (1 << st); proc.setNativeArp(arpOnToggle.getToggleState(), arpLatchToggle.getToggleState(), arpTypeBox.getSelectedId() - 1, arpRangeBox.getSelectedId() - 1, arpResBox.getSelectedId() - 1, arpLastStepBox.getSelectedId(), (int)std::lround(arpTempoSlider.getValue()), (int)std::lround(arpGateSlider.getValue()), (int)std::lround(arpSwingSlider.getValue()), mask); }
    void applyArpTool(int toolIdx) { uint8_t mask = 0; for (int st = 0; st < arpStepBtns.size(); ++st) if (arpStepBtns[st]->getToggleState()) mask |= (1 << st); int lastSt = juce::jlimit(1, 8, arpLastStepBox.getSelectedId()); if (toolIdx == 0) mask = 0xFF; else if (toolIdx == 1) mask = (uint8_t)(~mask); else if (toolIdx == 2) { juce::Random rng; mask = 0; for (int st = 0; st < lastSt; ++st) if (rng.nextFloat() > 0.38f) mask |= (1 << st); if (mask == 0) mask = 0x05; } else if (toolIdx == 3) { uint8_t top = (mask & 1) ? (1 << (lastSt - 1)) : 0; mask = (uint8_t)(((mask >> 1) & ((1 << (lastSt - 1)) - 1)) | top); } else if (toolIdx == 4) { uint8_t bot = (mask & (1 << (lastSt - 1))) ? 1 : 0; mask = (uint8_t)(((mask << 1) & ((1 << lastSt) - 1)) | bot); } else if (toolIdx == 5) mask = 0xAA; else if (toolIdx == 6) mask = 0x49; for (int st = 0; st < arpStepBtns.size(); ++st) arpStepBtns[st]->setToggleState((mask & (1 << st)) != 0, juce::dontSendNotification); pushArpState(); }
    void toggleArpOverlay() { if (compactPresetMode) setCompactPresetMode(false); bool show = !arpPanel.isVisible(); if (show) { seqPanel.setVisible(false); browserPanel.setVisible(false); seqEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); browserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7)); updateArpColors(); } arpPanel.setVisible(show); arpPanel.toFront(true); arpEditBtn.setColour(juce::TextButton::buttonColourId, show ? juce::Colour(0xffea580c) : juce::Colour(0xff0f766e)); }
    struct ArpOverlayPanel : public juce::Component { void paint(juce::Graphics& g) override { g.setColour(juce::Colour(0xf50f172a)); g.fillRoundedRectangle(getLocalBounds().toFloat(), 6.0f); g.setColour(juce::Colour(0xff38bdf8)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 6.0f, 1.5f); } };
        void initSeqPanel() {
        seqPanel.setVisible(false); addChildComponent(seqPanel);
        seqTitle.setText("MODULATION SEQUENCER (16 STEPS x 3 TRACKS)", juce::dontSendNotification); seqTitle.setFont(juce::FontOptions(15.0f, juce::Font::bold)); seqTitle.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); seqPanel.addAndMakeVisible(seqTitle);
        seqCloseBtn.setButtonText("X CLOSE"); seqCloseBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff7f1d1d)); seqCloseBtn.onClick = [this]() { toggleSeqOverlay(); }; seqPanel.addAndMakeVisible(seqCloseBtn);
        seqOnToggle.setButtonText("MOD SEQ ON"); seqOnToggle.setClickingTogglesState(true); seqOnToggle.onClick = [this]() { pushSeqState(); }; seqPanel.addAndMakeVisible(seqOnToggle);
        seqTrackBox.addItem("TRACK 1 (PITCH / OSC)", 1); seqTrackBox.addItem("TRACK 2 (CUTOFF / FLT)", 2); seqTrackBox.addItem("TRACK 3 (AMP / LFO)", 3); seqTrackBox.setSelectedId(2, juce::dontSendNotification); seqTrackBox.onChange = [this]() { syncSeqPanelFromPatch(); }; seqPanel.addAndMakeVisible(seqTrackBox);
        seqClrBtn.setButtonText("RESET 0"); seqClrBtn.onClick = [this]() { for (auto* s : seqStepSliders) s->setValue(0, juce::dontSendNotification); pushSeqState(); }; seqPanel.addAndMakeVisible(seqClrBtn);
        seqRndBtn.setButtonText("RANDOMIZE"); seqRndBtn.onClick = [this]() { juce::Random r; for (auto* s : seqStepSliders) s->setValue(r.nextInt(127) - 63, juce::dontSendNotification); pushSeqState(); }; seqPanel.addAndMakeVisible(seqRndBtn);
        for (int st = 0; st < 16; ++st) {
            auto* s = new juce::Slider(juce::Slider::LinearVertical, juce::Slider::TextBoxBelow); s->setRange(-64.0, 63.0, 1.0); s->setValue(0.0, juce::dontSendNotification); s->setTextBoxStyle(juce::Slider::TextBoxBelow, false, 44, 18); s->onValueChange = [this]() { pushSeqState(); }; seqPanel.addAndMakeVisible(s); seqStepSliders.add(s);
            auto* l = new juce::Label({}, juce::String(st + 1)); l->setJustificationType(juce::Justification::centred); l->setColour(juce::Label::textColourId, juce::Colour(0xff94a3b8)); seqPanel.addAndMakeVisible(l); seqStepLbls.add(l);
        }
        seqTitle.setBounds(20, 14, 440, 26); seqCloseBtn.setBounds(810, 14, 90, 26); seqOnToggle.setBounds(20, 54, 140, 30); seqTrackBox.setBounds(175, 54, 230, 30); seqClrBtn.setBounds(420, 54, 100, 30); seqRndBtn.setBounds(530, 54, 110, 30);
        for (int st = 0; st < 16; ++st) { seqStepLbls[st]->setBounds(20 + st * 55, 102, 50, 18); seqStepSliders[st]->setBounds(20 + st * 55, 122, 50, 290); }
    }
    void syncSeqPanelFromPatch() {
        const auto& raw = proc.bankData[proc.getCurrentProgram()]; seqOnToggle.setToggleState((raw[100] & 0x80) != 0, juce::dontSendNotification);
        seqOnToggle.setColour(juce::TextButton::buttonColourId, seqOnToggle.getToggleState() ? juce::Colour(0xffdc2626) : juce::Colour(0xff1e293b));
        int trk = juce::jlimit(0, 2, seqTrackBox.getSelectedId() - 1);
        for (int st = 0; st < 16; ++st) { int val = (int)(raw[104 + trk * 16 + st] & 0x7F); if (val >= 64) val -= 128; seqStepSliders[st]->setValue(val, juce::dontSendNotification); }
    }
    void pushSeqState() {
        seqOnToggle.setColour(juce::TextButton::buttonColourId, seqOnToggle.getToggleState() ? juce::Colour(0xffdc2626) : juce::Colour(0xff1e293b));
        std::array<int, 16> vals{}; for (int st = 0; st < 16; ++st) vals[st] = (int)std::lround(seqStepSliders[st]->getValue());
        proc.applyModSeqTrack(seqOnToggle.getToggleState(), seqTrackBox.getSelectedId() - 1, vals);
    }
    void toggleSeqOverlay() { if (compactPresetMode) setCompactPresetMode(false);
        bool show = !seqPanel.isVisible(); if (show) { arpPanel.setVisible(false); browserPanel.setVisible(false); arpEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); browserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7)); syncSeqPanelFromPatch(); }
        seqPanel.setVisible(show); seqPanel.toFront(true); seqEditBtn.setColour(juce::TextButton::buttonColourId, show ? juce::Colour(0xffea580c) : juce::Colour(0xff0f766e));
    }
            bool langIsEn = false;
    juce::String tr(const char* de, const char* en) const { return langIsEn ? juce::String(en) : juce::String(de); }
    void loadLangPref() {
        auto f = juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/lang.txt");
        if (f.existsAsFile()) langIsEn = (f.loadFileAsString().trim() == "EN");
    }
    void setLangPref(bool en) {
        langIsEn = en;
        auto f = juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/lang.txt");
        f.getParentDirectory().createDirectory();
        f.replaceWithText(en ? "EN" : "DE");
        refreshAllTooltips();
    }
    void refreshAllTooltips() {
        compactToggleBtn.setTooltip(tr("Kompakt-Modus ein-/ausklappen (Nur Preset- & Bank-Leiste)", "Toggle Compact Mode (Preset & Bank Strip Only)"));
        panicBtn.setTooltip(tr("PANIC: Alle Noten & FX-Fahnen sofort stoppen (NI Style)", "PANIC: Stop all notes & clear FX tails immediately (NI Style)"));
        fxLockBtn.setTooltip(tr("FX-Einstellungen beim Preset-Wechsel einfrieren (Omnisphere Style)", "Freeze FX settings across preset changes (Omnisphere Style)"));
        arpLockToggle.setTooltip(tr("Arpeggiator beim Preset-Wechsel eingefroren halten", "Keep Arpeggiator frozen across preset changes"));
        macroBuildSlider.setTooltip(tr("Steuert Cutoff + Tape Drive + Unison Fatness gleichzeitig", "Controls Cutoff + Tape Drive + Unison Fatness simultaneously"));
        macroSpaceSlider.setTooltip(tr("Steuert Hall Reverb + Sync Delay + Stereo Wide gleichzeitig", "Controls Hall Reverb + Sync Delay + Stereo Wide simultaneously"));
        brSaveBankBtn.setTooltip(tr("Komplette aktuelle 128-Patch-Bank als .syx in UserBanks speichern", "Save full 128-patch bank as .syx in UserBanks"));
        brDelBankBtn.setTooltip(tr("Aktuell gewaehlte User-Soundbank aus UserBanks loeschen", "Delete currently selected User Soundbank"));
    }
    void setCompactPresetMode(bool compact) {
        compactPresetMode = compact;
        int curW = getWidth() > 200 ? getWidth() : 980;
        float sc = (float)curW / 980.0f;
        if (compact) {
            arpPanel.setVisible(false); seqPanel.setVisible(false); browserPanel.setVisible(false); fxPanel.setVisible(false);
            arpEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
            seqEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
            browserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7));
            fxRackBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
        }
        for (auto* s : sliders) s->setVisible(!compact);
        int baseH = compact ? (midiKeyboard.isVisible() ? 362 : 248) : (midiKeyboard.isVisible() ? 854 : 740);
        int targetH = (int)std::lround((float)baseH * sc);
        setResizeLimits(480, 100, 3200, 3200);
        if (auto* cstr = getConstrainer()) cstr->setFixedAspectRatio(0.0);
        setSize(curW, targetH);
        compactToggleBtn.setColour(juce::TextButton::buttonColourId, compact ? juce::Colour(0xffca8a04) : juce::Colour(0xff334155));
        resized();
        repaint();
    }
    void toggleKeyboard() {
        bool show = !midiKeyboard.isVisible();
        juce::Component* arrK[8] = { &keybedFrame, &pitchWheel, &modWheel, &octDownBtn, &octUpBtn, &pitchLbl, &modLbl, &midiKeyboard };
        for (int idxK = 0; idxK < 8; ++idxK) arrK[idxK]->setVisible(show);
        keysBtn.setColour(juce::TextButton::buttonColourId, show ? juce::Colour(kThemes[lnf.themeIdx].accent) : juce::Colour(0xff334155));
        float sc = (float)getWidth() / 980.0f;
        int baseH = compactPresetMode ? (show ? 362 : 248) : (show ? 854 : 740);
        if (auto* cstr = getConstrainer()) { cstr->setFixedAspectRatio(980.0 / (double)baseH); cstr->setSizeLimits(686, (int)(baseH * 0.7), 1764, (int)(baseH * 1.8)); }
        setSize(getWidth(), (int)std::lround((float)baseH * sc));
    }
void applyTheme(int idx) {
    lnf.themeIdx = juce::jlimit(0, 3, idx); const auto& th = kThemes[lnf.themeIdx];
    lcdLabel.setColour(juce::Label::backgroundColourId, juce::Colour(th.lcdBg)); lcdLabel.setColour(juce::Label::textColourId, juce::Colour(th.lcdTxt));
    pitchWheel.accentCol = th.accent; modWheel.accentCol = th.accent; keybedFrame.accentCol = th.accent;
    auto tf = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("MS2000R/theme.txt");
    tf.getParentDirectory().createDirectory(); tf.replaceWithText(juce::String(lnf.themeIdx)); repaint();
}
void initBrowserPanel() {
        loadFavorites(); browserPanel.setVisible(false); addChildComponent(browserPanel);
        brTitle.setText("PATCH BROWSER", juce::dontSendNotification); brTitle.setFont(juce::FontOptions(14.0f, juce::Font::bold)); brTitle.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); browserPanel.addAndMakeVisible(brTitle);
        userBankBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff1e293b)); userBankBox.setColour(juce::ComboBox::textColourId, juce::Colours::white); userBankBox.setColour(juce::ComboBox::outlineColourId, juce::Colour(0xff475569));
        userBankBox.onChange = [this]() { int id = userBankBox.getSelectedId(); if (id == 1) { proc.reloadFactoryBank(); brPageOffset = 0; refreshBrowserGrid(); } else if (id >= 2 && (id - 2) < (int)savedBankFiles.size()) { proc.importSoundbankFile(savedBankFiles[id - 2], false); brPageOffset = 0; refreshBrowserGrid(); } };
        browserPanel.addAndMakeVisible(userBankBox);
        brAddFavBtn.setButtonText("+ FAV"); brAddFavBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff854d0e)); brAddFavBtn.setTooltip("Aktuellen Sound zu Favoriten hinzufuegen/entfernen"); brAddFavBtn.onClick = [this]() { toggleFavorite(proc.getCurrentProgram()); refreshBrowserGrid(); }; browserPanel.addAndMakeVisible(brAddFavBtn); brInitBtn.setButtonText("INIT"); brInitBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); brInitBtn.onClick = [this]() { proc.initCleanPatch(); }; browserPanel.addAndMakeVisible(brInitBtn);
        brSaveUserBtn.setButtonText("SAVE USER"); brSaveUserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7)); brSaveUserBtn.onClick = [this]() { promptSaveUserPatch(); }; browserPanel.addAndMakeVisible(brSaveUserBtn);
        brOpenFolderBtn.setButtonText("FINDER"); brOpenFolderBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155)); brOpenFolderBtn.onClick = [this]() { proc.getUserBanksDirectory().revealToUser(); }; browserPanel.addAndMakeVisible(brOpenFolderBtn);
        brCloseBtn.setButtonText("X CLOSE"); brCloseBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff7f1d1d)); brCloseBtn.onClick = [this]() { toggleBrowserOverlay(); }; browserPanel.addAndMakeVisible(brCloseBtn);
        brSearchBox.setTextToShowWhenEmpty("Filter patches...", juce::Colour(0xff94a3b8)); brSearchBox.setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff1e293b)); brSearchBox.setColour(juce::TextEditor::textColourId, juce::Colours::white); brSearchBox.onTextChange = [this]() { brPageOffset = 0; refreshBrowserGrid(); }; browserPanel.addAndMakeVisible(brSearchBox);
        brClearSearchBtn.setButtonText("CLEAR"); brClearSearchBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155)); brClearSearchBtn.onClick = [this]() { brSearchBox.clear(); brPageOffset = 0; refreshBrowserGrid(); }; browserPanel.addAndMakeVisible(brClearSearchBtn);
        const char* bNames[] = { "FAVS", "1-48", "49-96", "97-128", "A", "B", "C", "D", "E", "F", "G", "H" };
        for (int b = 0; b < 12; ++b) { auto* tb = new juce::TextButton(bNames[b]); tb->onClick = [this, b]() { brSearchBox.clear(); if (b == 0) { brSelectedBank = -2; brPageOffset = 0; } else if (b <= 3) { brSelectedBank = -1; brPageOffset = (b - 1) * 48; } else { brSelectedBank = b - 4; brPageOffset = 0; } refreshBrowserGrid(); }; browserPanel.addAndMakeVisible(tb); brBankTabs.add(tb); }
        for (int i = 0; i < 48; ++i) { auto* pb = new FavTileButton("-"); pb->setTooltip("Linksklick: Laden | Rechtsklick: Favorit"); pb->onClick = [this, i]() { if (i < (int)brVisibleIndices.size()) { proc.setCurrentProgram(brVisibleIndices[i]); refreshBrowserGrid(); } }; pb->onRightClick = [this, i]() { if (i < (int)brVisibleIndices.size()) { toggleFavorite(brVisibleIndices[i]); refreshBrowserGrid(); } }; browserPanel.addAndMakeVisible(pb); brPatchTiles.add(pb); }
                brSaveBankBtn.setButtonText("SAVE BANK"); brSaveBankBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
        brSaveBankBtn.setTooltip("Komplette aktuelle 128-Patch-Bank als .syx in UserBanks speichern");
        brSaveBankBtn.onClick = [this]() { promptSaveFullBank(); };
        browserPanel.addAndMakeVisible(brSaveBankBtn);
        brDelBankBtn.setButtonText("DEL BANK"); brDelBankBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff991b1b));
        brDelBankBtn.setTooltip("Aktuell gewaehlte User-Soundbank aus UserBanks loeschen");
        brDelBankBtn.onClick = [this]() {
            int id = userBankBox.getSelectedId();
            if (id >= 2 && (id - 2) < (int)savedBankFiles.size()) {
                auto f = savedBankFiles[id - 2];
                f.deleteFile();
                proc.statusMsg = "DELETED BANK: " + f.getFileNameWithoutExtension().toUpperCase();
                userBankBox.setSelectedId(1, juce::dontSendNotification);
                proc.reloadFactoryBank();
                rebuildUserBankList();
                refreshBrowserGrid();
            }
        };
        browserPanel.addAndMakeVisible(brDelBankBtn);
        brTitle.setBounds(20, 10, 126, 24); userBankBox.setBounds(150, 10, 232, 24); brSaveBankBtn.setBounds(386, 10, 74, 24); brDelBankBtn.setBounds(464, 10, 68, 24); brAddFavBtn.setBounds(536, 10, 50, 24); brInitBtn.setBounds(590, 10, 46, 24); brSaveUserBtn.setBounds(640, 10, 82, 24); brOpenFolderBtn.setBounds(726, 10, 78, 24); brCloseBtn.setBounds(810, 10, 90, 24);         const char* catNames[5] = { "BASS", "LEAD", "PAD", "ARP", "SEQ" };
        for (int ct = 0; ct < 5; ++ct) {
            auto* cb = new juce::TextButton(catNames[ct]);
            cb->setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
            cb->setTooltip("Nach Kategorie " + juce::String(catNames[ct]) + " filtern");
            juce::String kw = juce::String(catNames[ct]).toLowerCase();
            cb->onClick = [this, kw]() { brSearchBox.setText(kw, true); };
            browserPanel.addAndMakeVisible(cb); brCatBtns.add(cb);
        }
        brSearchBox.setBounds(20, 40, 480, 26);
        for (int ct = 0; ct < 5; ++ct) brCatBtns[ct]->setBounds(506 + ct * 60, 40, 56, 26);
        brClearSearchBtn.setBounds(810, 40, 90, 26);
        for (int b = 0; b < 4; ++b) brBankTabs[b]->setBounds(20 + b * 78, 72, 74, 24);
        for (int b = 4; b < 12; ++b) brBankTabs[b]->setBounds(340 + (b - 4) * 70, 72, 66, 24);
        for (int i = 0; i < 48; ++i) { int col = i % 6, row = i / 6; brPatchTiles[i]->setBounds(20 + col * 147, 104 + row * 42, 143, 37); }
    }
    juce::File getFavFile() const { return juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("MS2000R/favorites.txt"); }
    void loadFavorites() { favSet.clear(); auto f = getFavFile(); if (f.existsAsFile()) { juce::StringArray lines; lines.addLines(f.loadFileAsString()); for (auto& ln : lines) if (ln.trim().isNotEmpty()) favSet.insert(ln.trim().getIntValue()); } }
    void toggleFavorite(int idx) { if (favSet.count(idx)) favSet.erase(idx); else favSet.insert(idx); juce::String out; for (int id : favSet) out += juce::String(id) + "\n"; auto f = getFavFile(); f.getParentDirectory().createDirectory(); f.replaceWithText(out); proc.statusMsg = favSet.count(idx) ? ("FAVORITE: " + proc.getProgramName(idx)) : ("UNFAV: " + proc.getProgramName(idx)); }
        void promptSaveFullBank() {
        auto* aw = new juce::AlertWindow("Save Full 128-Patch Bank", "Name fuer die komplette Soundbank (.syx):", juce::MessageBoxIconType::NoIcon);
        aw->addTextEditor("bname", "KMBeatz_Bank_" + juce::Time::getCurrentTime().formatted("%Y%m%d"), "Bank Name:");
        aw->addButton("SAVE BANK", 1, juce::KeyPress(juce::KeyPress::returnKey)); aw->addButton("CANCEL", 0, juce::KeyPress(juce::KeyPress::escapeKey));
        aw->enterModalState(true, juce::ModalCallbackFunction::create([this, aw](int res) {
            std::unique_ptr<juce::AlertWindow> ptr(aw);
            if (res == 1) { proc.exportFullBankToUserLibrary(aw->getTextEditorContents("bname")); rebuildUserBankList(); }
        }));
    }
    void promptSaveUserPatch() {
        auto* aw = new juce::AlertWindow("Save Patch to UserBanks", "Gib einen Namen fuer dein Preset ein:", juce::MessageBoxIconType::NoIcon);
        aw->addTextEditor("pname", proc.getProgramName(proc.getCurrentProgram()).fromFirstOccurrenceOf(": ", false, false).trim(), "Preset Name:");
        aw->addButton("SAVE", 1, juce::KeyPress(juce::KeyPress::returnKey)); aw->addButton("CANCEL", 0, juce::KeyPress(juce::KeyPress::escapeKey));
        aw->enterModalState(true, juce::ModalCallbackFunction::create([this, aw](int res) { std::unique_ptr<juce::AlertWindow> ptr(aw); if (res == 1) { proc.saveToUserLibrary(aw->getTextEditorContents("pname")); rebuildUserBankList(); refreshBrowserGrid(); } }));
    }
    void refreshBrowserGrid() {
        juce::String q = brSearchBox.getText().trim().toLowerCase(); brVisibleIndices.clear(); int cur = proc.getCurrentProgram();
        if (q.isNotEmpty()) { for (int i = 0; i < 128 && (int)brVisibleIndices.size() < 48; ++i) if (proc.getProgramName(i).toLowerCase().contains(q)) brVisibleIndices.push_back(i); }
        else if (brSelectedBank == -2) { for (int id : favSet) if (id >= 0 && id < 128 && (int)brVisibleIndices.size() < 48) brVisibleIndices.push_back(id); }
        else if (brSelectedBank == -1) { for (int i = brPageOffset; i < 128 && (int)brVisibleIndices.size() < 48; ++i) brVisibleIndices.push_back(i); }
        else { for (int s = 0; s < 16; ++s) brVisibleIndices.push_back(brSelectedBank * 16 + s); }
        for (int b = 0; b < brBankTabs.size(); ++b) { bool act = q.isEmpty() && ((b == 0 && brSelectedBank == -2) || (b >= 1 && b <= 3 && brSelectedBank == -1 && brPageOffset == (b - 1) * 48) || (b >= 4 && brSelectedBank == b - 4)); brBankTabs[b]->setColour(juce::TextButton::buttonColourId, act ? juce::Colour(kThemes[lnf.themeIdx].accent) : (b == 0 ? juce::Colour(0xff854d0e) : juce::Colour(0xff1e293b))); }
        for (int i = 0; i < brPatchTiles.size(); ++i) { if (i < (int)brVisibleIndices.size()) { int idx = brVisibleIndices[i]; bool isFav = favSet.count(idx) > 0; brPatchTiles[i]->setVisible(true); brPatchTiles[i]->setButtonText((isFav ? "* " : "") + proc.getProgramName(idx)); brPatchTiles[i]->setColour(juce::TextButton::buttonColourId, idx == cur ? juce::Colour(kThemes[lnf.themeIdx].accent) : (isFav ? juce::Colour(0xff422006) : juce::Colour(0xff1e293b))); } else brPatchTiles[i]->setVisible(false); }
    }
void rebuildUserBankList() { int prevId = userBankBox.getSelectedId(); userBankBox.clear(juce::dontSendNotification); userBankBox.addItem("LIBRARY: FACTORY BANK (128 PRESETS)", 1); savedBankFiles.clear(); auto files = proc.getUserBanksDirectory().findChildFiles(juce::File::findFiles, false, "*.syx;*.mid;*.SYX;*.MID"); files.sort(); for (int i = 0; i < files.size(); ++i) { savedBankFiles.push_back(files[i]); int kb = (int)(files[i].getSize() / 1024); userBankBox.addItem("USER: " + files[i].getFileNameWithoutExtension() + " (" + juce::String(kb > 0 ? kb : 1) + " KB)", i + 2); } if (prevId > 0 && prevId <= userBankBox.getNumItems()) userBankBox.setSelectedId(prevId, juce::dontSendNotification); else userBankBox.setSelectedId(1, juce::dontSendNotification); }
void toggleBrowserOverlay() { if (compactPresetMode) setCompactPresetMode(false);
    bool show = !browserPanel.isVisible();
    if (show) { arpPanel.setVisible(false); seqPanel.setVisible(false); arpEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); seqEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e)); rebuildUserBankList(); brSelectedBank = -1; brPageOffset = (proc.getCurrentProgram() / 48) * 48; refreshBrowserGrid(); }
    browserPanel.setVisible(show); browserPanel.toFront(true); browserBtn.setColour(juce::TextButton::buttonColourId, show ? juce::Colour(0xffea580c) : juce::Colour(0xff0284c7));
}
void initFxPanel() {
    fxPanel.setVisible(false); addChildComponent(fxPanel);
    fxTitle.setText("STUDIO MASTER FX RACK (8 POST-DSP EFFECTS)", juce::dontSendNotification);
    fxTitle.setFont(juce::FontOptions(15.0f, juce::Font::bold)); fxTitle.setColour(juce::Label::textColourId, juce::Colour(0xffe879f9)); fxPanel.addAndMakeVisible(fxTitle);
    fxCloseBtn.setButtonText("X CLOSE"); fxCloseBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff7f1d1d)); fxCloseBtn.onClick = [this]() { toggleFxOverlay(); }; fxPanel.addAndMakeVisible(fxCloseBtn);
    fxBypassBtn.setButtonText("FX BYPASSED"); fxBypassBtn.setClickingTogglesState(true); fxBypassBtn.setToggleState(false, juce::dontSendNotification);
    fxBypassBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff475569));
    fxBypassBtn.onClick = [this]() { bool on = fxBypassBtn.getToggleState(); proc.fxEnabled.store(on); fxBypassBtn.setButtonText(on ? "FX ACTIVE" : "FX BYPASSED"); fxBypassBtn.setColour(juce::TextButton::buttonColourId, on ? juce::Colour(0xff16a34a) : juce::Colour(0xff475569)); };
    fxPanel.addAndMakeVisible(fxBypassBtn);
    const char* names[8] = { "TAPE DRIVE", "SUB BASS", "BITCRUSH", "STEREO WIDE", "SYNC TREMOLO", "STEREO CHORUS", "SYNC DELAY", "HALL REVERB" };
    const double defVals[8] = { 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0 };
    juce::AudioParameterFloat* params[8] = { proc.fxDriveParam, proc.fxSubParam, proc.fxCrushParam, proc.fxWideParam, proc.fxTremParam, proc.fxChorusParam, proc.fxDelayParam, proc.fxReverbParam };
    for (int i = 0; i < 8; ++i) {
        auto* s = new ResettableFxSlider(defVals[i]);
        s->setRange(0.0, 1.0, 0.01); s->setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 18);
        s->setDoubleClickReturnValue(true, defVals[i]);
        if (params[i]) s->setValue(params[i]->get(), juce::dontSendNotification);
        auto* prm = params[i];
        s->onValueChange = [this, s, prm, names, i]() {
            float v = (float)s->getValue();
            if (prm) { prm->beginChangeGesture(); prm->setValueNotifyingHost(v); prm->endChangeGesture(); }
            proc.statusMsg = juce::String(names[i]) + ": " + juce::String((int)std::lround(v * 100.0f)) + "%";
        };
        fxPanel.addAndMakeVisible(s); fxSliders.add(s);
        auto* l = new juce::Label({}, names[i]); l->setFont(juce::FontOptions(11.5f, juce::Font::bold)); l->setJustificationType(juce::Justification::centred); l->setColour(juce::Label::textColourId, juce::Colour(0xfff8fafc));
        fxPanel.addAndMakeVisible(l); fxLbls.add(l);
    }
    delayDivBox.addItem("DLY: OFF", 1); delayDivBox.addItem("DLY: 1/16", 2); delayDivBox.addItem("DLY: 1/8", 3); delayDivBox.addItem("DLY: 1/8 DOT", 4);
    delayDivBox.addItem("DLY: 1/4", 5); delayDivBox.addItem("DLY: 1/4 TRIP", 6); delayDivBox.addItem("DLY: 1/2", 7);
    delayDivBox.setSelectedId(4, juce::dontSendNotification);
    delayDivBox.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff1e293b));
    delayDivBox.setColour(juce::ComboBox::textColourId, juce::Colours::white);
    delayDivBox.setTooltip("Delay-Taktraster synchron zum FL Studio BPM");
    delayDivBox.onChange = [this]() { int id = delayDivBox.getSelectedId(); if (id > 0) { proc.delayDivMode.store(id - 1); proc.statusMsg = "SYNC " + delayDivBox.getText() + " @ " + juce::String((int)std::lround(proc.getDawBpm() > 20 ? proc.getDawBpm() : 120)) + " BPM"; } };
    fxPanel.addAndMakeVisible(delayDivBox);
    fxResetBtn.setButtonText("RESET FX");
    fxResetBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff334155));
    fxResetBtn.setTooltip("Alle 8 Effekt-Regler auf Standardwert zuruecksetzen");
    fxResetBtn.onClick = [this]() {
        const double defs[8] = { 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0 };
        for (int i = 0; i < 8 && i < fxSliders.size(); ++i) fxSliders[i]->setValue(defs[i], juce::sendNotificationSync); uniSlider.setValue(0.0, juce::sendNotificationSync);
        proc.statusMsg = "FX RACK: RESET TO DEFAULT";
    };
    fxPanel.addAndMakeVisible(fxResetBtn);
        uniLabel.setText("UNISON FAT:", juce::dontSendNotification); uniLabel.setFont(juce::FontOptions(11.0f, juce::Font::bold)); uniLabel.setColour(juce::Label::textColourId, juce::Colour(0xfff8fafc)); fxPanel.addAndMakeVisible(uniLabel);
    uniSlider.setRange(0.0, 1.0, 0.01); uniSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 44, 20);
    uniSlider.setTooltip("Stereo Unison Micro-Detune & Fatness");
    uniSlider.onValueChange = [this]() { float v = (float)uniSlider.getValue(); if (proc.fxUnisonParam) { proc.fxUnisonParam->beginChangeGesture(); proc.fxUnisonParam->setValueNotifyingHost(v); proc.fxUnisonParam->endChangeGesture(); } proc.statusMsg = "UNISON FAT: " + juce::String((int)std::lround(v * 100.0f)) + "%"; };
    fxPanel.addAndMakeVisible(uniSlider);
        fxLockBtn.setButtonText("LOCK FX"); fxLockBtn.setClickingTogglesState(true);
    fxLockBtn.setTooltip("FX-Einstellungen beim Preset-Wechsel einfrieren (Omnisphere Style)");
    fxLockBtn.onClick = [this]() {
        bool lk = fxLockBtn.getToggleState(); proc.lockFxOnPresetChange.store(lk);
        fxLockBtn.setColour(juce::TextButton::buttonColourId, lk ? juce::Colour(0xffca8a04) : juce::Colour(0xff1e293b));
        proc.statusMsg = lk ? "FX LOCKED ON PRESET CHANGE" : "FX UNLOCKED";
    };
    fxPanel.addAndMakeVisible(fxLockBtn);
    macro1Lbl.setText("MACRO 1: BUILDUP", juce::dontSendNotification); macro1Lbl.setFont(juce::FontOptions(11.0f, juce::Font::bold)); macro1Lbl.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); fxPanel.addAndMakeVisible(macro1Lbl);
    macroBuildSlider.setRange(0.0, 1.0, 0.01); macroBuildSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 46, 20);
    macroBuildSlider.setTooltip("Steuert Cutoff + Tape Drive + Unison Fatness gleichzeitig");
    macroBuildSlider.onValueChange = [this]() {
        float v = (float)macroBuildSlider.getValue();
        if (proc.macroBuildParam) { proc.macroBuildParam->beginChangeGesture(); proc.macroBuildParam->setValueNotifyingHost(v); proc.macroBuildParam->endChangeGesture(); }
        proc.applyMacroBuildup(v);
    };
    fxPanel.addAndMakeVisible(macroBuildSlider);
    macro2Lbl.setText("MACRO 2: SPACE", juce::dontSendNotification); macro2Lbl.setFont(juce::FontOptions(11.0f, juce::Font::bold)); macro2Lbl.setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8)); fxPanel.addAndMakeVisible(macro2Lbl);
    macroSpaceSlider.setRange(0.0, 1.0, 0.01); macroSpaceSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 46, 20);
    macroSpaceSlider.setTooltip("Steuert Hall Reverb + Sync Delay + Stereo Wide gleichzeitig");
    macroSpaceSlider.onValueChange = [this]() {
        float v = (float)macroSpaceSlider.getValue();
        if (proc.macroSpaceParam) { proc.macroSpaceParam->beginChangeGesture(); proc.macroSpaceParam->setValueNotifyingHost(v); proc.macroSpaceParam->endChangeGesture(); }
        proc.applyMacroSpace(v);
    };
    fxPanel.addAndMakeVisible(macroSpaceSlider);
    fxLockBtn.setBounds(20, 416, 96, 26); macro1Lbl.setBounds(130, 416, 130, 26); macroBuildSlider.setBounds(262, 416, 240, 26); macro2Lbl.setBounds(520, 416, 120, 26); macroSpaceSlider.setBounds(642, 416, 258, 26);
    fxTitle.setBounds(20, 14, 230, 26); uniLabel.setBounds(250, 14, 76, 26); uniSlider.setBounds(326, 14, 100, 26); fxResetBtn.setBounds(430, 14, 90, 26); delayDivBox.setBounds(530, 14, 140, 26); fxBypassBtn.setBounds(680, 14, 120, 26); fxCloseBtn.setBounds(810, 14, 90, 26);
    for (int i = 0; i < 8; ++i) {
        int col = i % 4, row = i / 4;
        int x = 35 + col * 220, y = 58 + row * 190;
        auto* rb = new juce::TextButton("RST");
        rb->setColour(juce::TextButton::buttonColourId, juce::Colour(0xff1e293b));
        rb->setTooltip("Diesen Effekt auf Standardwert zuruecksetzen");
        double dv = defVals[i];
        rb->onClick = [this, i, dv]() { if (i < fxSliders.size()) fxSliders[i]->setValue(dv, juce::sendNotificationSync); };
        fxPanel.addAndMakeVisible(rb); fxSingleResetBtns.add(rb);
        fxLbls[i]->setBounds(x, y, 140, 22);
        rb->setBounds(x + 142, y, 38, 22);
        fxSliders[i]->setBounds(x + 35, y + 24, 110, 125);
    }
}
void toggleFxOverlay() { if (compactPresetMode) setCompactPresetMode(false);
    bool show = !fxPanel.isVisible();
    if (show) {
        arpPanel.setVisible(false); seqPanel.setVisible(false); browserPanel.setVisible(false);
        arpEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
        seqEditBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0f766e));
        browserBtn.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff0284c7));
        juce::AudioParameterFloat* params[8] = { proc.fxDriveParam, proc.fxSubParam, proc.fxCrushParam, proc.fxWideParam, proc.fxTremParam, proc.fxChorusParam, proc.fxDelayParam, proc.fxReverbParam };
        for (int i = 0; i < 8 && i < fxSliders.size(); ++i) if (params[i]) fxSliders[i]->setValue(params[i]->get(), juce::dontSendNotification);
    }
    fxPanel.setVisible(show); fxPanel.toFront(true);
    fxRackBtn.setColour(juce::TextButton::buttonColourId, show ? juce::Colour(0xffea580c) : juce::Colour(0xff9333ea));
}
    void mouseDown(const juce::MouseEvent& e) override { if (e.mods.isPopupMenu()) showContextMenu(); }
    void showContextMenu() {
        juce::PopupMenu m, thMenu, zmMenu, cpuMenu, bkMenu;
        const char* tNames[4] = { "Classic Blue", "Stealth Dark", "Silver Rack", "Cyber Neon" };
        for (int i = 0; i < 4; ++i) thMenu.addItem(100 + i, tNames[i], true, lnf.themeIdx == i);
        zmMenu.addItem(201, "Zoom 75%"); zmMenu.addItem(202, "Zoom 100%"); zmMenu.addItem(203, "Zoom 125%"); zmMenu.addItem(204, "Zoom 150%");
        int curCpu = proc.cpuMode.load();
        cpuMenu.addItem(300, "CPU: ECO (Sparmodus)", true, curCpu == 0);
        cpuMenu.addItem(301, "CPU: STD (Standard)", true, curCpu == 1);
        cpuMenu.addItem(302, "CPU: HQ (Maximum)", true, curCpu == 2);
        int curBk = proc.getCurrentProgram() / 16;
        for (int b = 0; b < 8; ++b) bkMenu.addItem(400 + b, "Bank " + juce::String::charToString("ABCDEFGH"[b]), true, curBk == b);

        m.addSectionHeader("MS2000R STUDIO MENU");
                juce::PopupMenu langMenu;
        langMenu.addItem(750, "Deutsch (Standard)", true, !langIsEn);
        langMenu.addItem(751, "English", true, langIsEn);
        m.addSubMenu(tr("Sprache / Language", "Language / Sprache"), langMenu);
        m.addSeparator();
        m.addSubMenu(tr("Theme / Farb-Design", "Theme / Color Design"), thMenu);
        m.addSubMenu(tr("Fenstergroesse / Zoom", "Window Size / Zoom"), zmMenu);
        m.addSubMenu(tr("Bank Auswahl (A - H)", "Bank Select (A - H)"), bkMenu);
        m.addSubMenu(tr("CPU-Leistungsmodus", "CPU Performance Mode"), cpuMenu);
        m.addSeparator();
        m.addItem(501, tr("Patch Browser oeffnen", "Open Patch Browser"));
        m.addItem(502, tr("FX Rack (9 Effekte) oeffnen", "Open FX Rack (9 Effects)"));
        m.addItem(503, tr("Arpeggiator Editor oeffnen", "Open Arpeggiator Editor"));
        m.addItem(504, tr("Mod-Sequencer Editor oeffnen", "Open Mod-Sequencer Editor"));
        m.addItem(515, tr("Kompakt-Modus (Nur Preset-Leiste / Regler ausblenden)", "Compact Mode (Preset & Bank Strip Only)"), true, compactPresetMode);
        m.addItem(505, tr("3D-Klaviatur ein-/ausklappen", "Toggle 3D Performance Keyboard"), true, midiKeyboard.isVisible());
        m.addSeparator();
        m.addItem(512, tr("Aktuellen Sound zu Favoriten hinzu/entfernen", "Toggle Favorite on Current Patch"), true, favSet.count(proc.getCurrentProgram()) > 0);
        m.addItem(701, tr("Undo Sound Change (Zurueck)", "Undo Sound Change"), !proc.undoStack.empty());
        m.addItem(702, tr("Redo Sound Change (Vorwaerts)", "Redo Sound Change"), !proc.redoStack.empty());
        m.addItem(703, tr("LOCK FX bei Preset-Wechsel", "LOCK FX on Preset Change"), true, proc.lockFxOnPresetChange.load());
        m.addItem(704, tr("LOCK ARP bei Preset-Wechsel", "LOCK ARP on Preset Change"), true, proc.lockArpOnPresetChange.load());
        m.addSeparator();
        m.addItem(510, tr("INIT PATCH (Sauberer Startsound)", "INIT PATCH (Clean Saw Start)"));
        m.addItem(511, tr("Sound in UserBanks speichern", "Save Patch to UserBanks..."));
        m.addItem(513, proc.wavRecording.load() ? tr("WAV-Aufnahme STOPPEN & speichern", "STOP WAV Recording & Save") : tr("WAV-Aufnahme STARTEN (REC)", "START WAV Recording (REC)"));
        m.addSeparator();
        juce::PopupMenu velMenu, legMenu;
        int curV = proc.velCurveMode.load();
        velMenu.addItem(600, "Velocity: LINEAR (Standard)", true, curV == 0);
        velMenu.addItem(601, tr("Velocity: SOFT (Weiche Pads)", "Velocity: SOFT (Gentle Pads)"), true, curV == 1);
        velMenu.addItem(602, tr("Velocity: HARD (Dynamisch)", "Velocity: HARD (Dynamic)"), true, curV == 2);
        velMenu.addItem(603, "Velocity: FIXED 127 (Max Punch)", true, curV == 3);
        bool curL = proc.monoLegatoMode.load(); int curG = proc.glideTimeMs.load();
        legMenu.addItem(610, tr("Mono Legato aktivieren (Sylenth1 Style)", "Enable Mono Legato (Sylenth1 Style)"), true, curL);
        legMenu.addSeparator();
        legMenu.addItem(611, tr("Glide Zeit: 40 ms (Fast)", "Glide Time: 40 ms (Fast)"), true, curG == 40);
        legMenu.addItem(612, tr("Glide Zeit: 85 ms (Lead)", "Glide Time: 85 ms (Lead)"), true, curG == 85);
        legMenu.addItem(613, tr("Glide Zeit: 160 ms (303 Slide)", "Glide Time: 160 ms (303 Slide)"), true, curG == 160);
        legMenu.addItem(614, tr("Glide Zeit: 320 ms (Slow)", "Glide Time: 320 ms (Slow)"), true, curG == 320);
        m.addSubMenu(tr("Velocity Kurve (NI Style)", "Velocity Curve (NI Style)"), velMenu);
        m.addSubMenu("Mono Legato & Glide (Sylenth1)", legMenu);
        m.addItem(620, "PANIC: All Notes & FX Off (!)");
        m.addSeparator();
        
        m.addItem(508, tr("User-Baenke im Finder oeffnen", "Open UserBanks Folder in Finder"));
        m.addItem(509, tr("ROM-Ordner im Finder oeffnen", "Open ROM Folder in Finder"));
        m.addSeparator();
        m.addItem(507, "About / Plugin Info (KMBeatz 61)...");

        m.showMenuAsync(juce::PopupMenu::Options(), [this](int res) {
            if (res >= 100 && res <= 103) applyTheme(res - 100);
            else if (res >= 201 && res <= 204) {
                float sc = (res == 201) ? 0.75f : (res == 202 ? 1.0f : (res == 203 ? 1.25f : 1.5f));
                int baseH = compactPresetMode ? (midiKeyboard.isVisible() ? 362 : 248) : (midiKeyboard.isVisible() ? 854 : 740);
                setSize((int)std::lround(980.0f * sc), (int)std::lround((float)baseH * sc));
            } else if (res >= 300 && res <= 302) {
                proc.cpuMode.store(res - 300);
                proc.statusMsg = "CPU MODE: " + juce::String(res == 300 ? "ECO" : (res == 301 ? "STD" : "HQ"));
            } else if (res >= 400 && res <= 407) {
                proc.setCurrentProgram((res - 400) * 16);
            } else if (res == 501) toggleBrowserOverlay();
            else if (res == 502) toggleFxOverlay();
            else if (res == 503) toggleArpOverlay();
            else if (res == 504) toggleSeqOverlay();
            else if (res == 505) toggleKeyboard();
            else if (res == 515) setCompactPresetMode(!compactPresetMode);
            else if (res >= 600 && res <= 603) { proc.velCurveMode.store(res - 600); proc.statusMsg = "VEL CURVE UPDATED"; }
            else if (res == 610) { bool nv = !proc.monoLegatoMode.load(); proc.monoLegatoMode.store(nv); proc.statusMsg = nv ? "MONO LEGATO: ON" : "MONO LEGATO: OFF"; }
            else if (res >= 611 && res <= 614) { int ms = (res == 611 ? 40 : (res == 612 ? 85 : (res == 613 ? 160 : 320))); proc.glideTimeMs.store(ms); proc.monoLegatoMode.store(true); proc.statusMsg = "GLIDE: " + juce::String(ms) + " MS"; }
            else if (res == 620) proc.triggerPanic();
            else if (res == 506) romsBtn.triggerClick();
            else if (res == 750) { setLangPref(false); proc.statusMsg = "SPRACHE: DEUTSCH"; }
            else if (res == 751) { setLangPref(true); proc.statusMsg = "LANGUAGE: ENGLISH"; }
            else if (res == 701) proc.performUndo();
            else if (res == 702) proc.performRedo();
            else if (res == 703) { fxLockBtn.triggerClick(); }
            else if (res == 704) { arpLockToggle.triggerClick(); }
            else if (res == 510) proc.initCleanPatch();
            else if (res == 512) { toggleFavorite(proc.getCurrentProgram()); if (browserPanel.isVisible()) refreshBrowserGrid(); }
            else if (res == 511) promptSaveUserPatch();
            else if (res == 513) proc.toggleWavRecording(true);
            else if (res == 508) proc.getUserBanksDirectory().revealToUser();
            else if (res == 509) { auto d = proc.getRomDirectory(); d.createDirectory(); d.revealToUser(); }
            else if (res == 507) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::InfoIcon,
                    "MS2000R Studio Edition - Plugin Info",
                    "Original Emulator Core & Project:\n"
                    "  sd88me (mpc-vst-ms2kr)\n\n"
                    "macOS VST3/CLAP Port & Custom Studio Mods:\n"
                    "  KMBeatz 61\n\n"
                    "1. macOS Port & DAW Integration:\n"
                    "  - Native macOS Intel (x86_64) VST3 & CLAP Build\n"
                    "  - Full DAW State Save & Recall + Persistent MIDI Learn\n"
                    "  - Live Automation Sync & 0-127 Value Display\n"
                    "  - Direct 24-Bit WAV Recorder (REC) with Auto-Finder Reveal\n\n"
                    "2. Patch Browser, Favorites & Bank Manager:\n"
                    "  - 48-Slot Patch Browser + Category Chips (BASS/LEAD/PAD/ARP/SEQ)\n"
                    "  - Favorites System (FAV Button & Right-Click Tile Marking)\n"
                    "  - Auto-Archived User Soundbank Library + Full Bank Export/Delete\n"
                    "  - INIT PATCH (Clean Saw), MUTATE, RANDOM & A/B Compare\n\n"
                    "3. Editors, 3D UI & Performance:\n"
                    "  - Pro Arpeggiator Editor (3D LED Step Pads & DAW BPM Sync)\n"
                    "  - 3-Track 16-Step Modulation Sequencer Editor\n"
                    "  - 9-Slot Post-DSP Master FX Rack (BPM Sync Delay & Unison Fat)\n"
                    "  - Live LCD Oscilloscope & Stereo VU Meter + 4 Themes\n"
                    "  - 3D Performance Keybed (Pitch/Mod Wheels) & Cached Knob Rendering\n"
                    "  - Smart Auto-Idle CPU Saver & Double-Click Knob Reset\n"
                    "  - Pro Synth Tools: NI Panic (!), Velocity Curves & Sylenth1 Mono-Legato Glide\n"
                    "  - Flagship Studio Tools: 20-Step Undo/Redo, LOCK FX/ARP & Dual Performance Macros",
                    "OK"
                );
            }
            else if (res == 508) proc.getUserBanksDirectory().revealToUser();
            else if (res == 509) { auto d = proc.getRomDirectory(); d.createDirectory(); d.revealToUser(); }
            else if (res == 507) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::InfoIcon,
                    "MS2000R Studio Edition - Plugin Info",
                    "Original Emulator Core & Project:\n"
                    "  sd88me (mpc-vst-ms2kr)\n\n"
                    "macOS VST3/CLAP Port & Custom Studio Mods:\n"
                    "  KMBeatz 61\n\n"
                    "1. macOS Port & DAW Integration:\n"
                    "  - Native macOS Intel (x86_64) VST3 & CLAP Build\n"
                    "  - Full DAW State Save & Recall (Presets, FX, Wheels)\n"
                    "  - Live Automation Sync & 0-127 Value Display\n"
                    "  - Plug & Play ROM Folder Selector (ROMS)\n\n"
                    "2. Patch Browser & Sound Design:\n"
                    "  - 48-Slot Patch Browser (6x8 Grid) + Live Search\n"
                    "  - Auto-Archived User Soundbank Library (.syx / .mid)\n"
                    "  - .syx Export, Factory Reset, MUTATE, RANDOM & A/B Compare\n\n"
                    "3. Editors & Performance Controller:\n"
                    "  - Arpeggiator Editor (DAW BPM Sync & 7 Pattern Tools)\n"
                    "  - 3-Track 16-Step Modulation Sequencer Editor\n"
                    "  - 3D Performance Keybed with Pitch & Mod Wheels\n\n"
                    "4. Master FX Rack, 3D UI & Performance:\n"
                    "  - 8-Slot Post-DSP Master FX Rack (BPM Sync Delay & OFF)\n"
                    "  - 3D Rotary Knobs, 4 Themes, Right-Click Studio Menu\n"
                    "  - Live LCD Status Overlay & One-Shot Hover Tooltips\n"
                    "  - Smart Auto-Idle CPU Saver & Double-Click Knob Reset",
                    "OK"
                );
            }
        });
    }
    void rebuildPatchMenu() {
        patchBox.clear(juce::dontSendNotification); auto* rootMenu = patchBox.getRootMenu(); const char banks[] = "ABCDEFGH";
        for (int b = 0; b < 8; ++b) { juce::PopupMenu sub; for (int s = 0; s < 16; ++s) { int idx = b * 16 + s; sub.addItem(idx + 1, proc.getProgramName(idx)); } rootMenu->addSubMenu("Bank " + juce::String::charToString(banks[b]), sub); }
        patchBox.setSelectedId(proc.getCurrentProgram() + 1, juce::dontSendNotification); lastMenuRev = proc.menuRevision.load();
    }
    void paint(juce::Graphics& g) override {
        g.saveState();
        g.addTransform(juce::AffineTransform::scale((float)getWidth() / 980.0f));
        const auto& th = kThemes[lnf.themeIdx]; juce::ColourGradient bodyGrad(juce::Colour(th.bgTop), 0.0f, 0.0f, juce::Colour(th.bgBot), 0.0f, 740.0f, false);
        g.setGradientFill(bodyGrad); g.fillAll(); g.setColour(juce::Colour(0xff0f151f)); g.fillRect(0, 0, 22, 740); g.fillRect(980 - 22, 0, 22, getHeight());
        g.setColour(juce::Colour(0xff475569)); for (int ry : { 28, 740 - 28 }) { g.fillRoundedRectangle(5.0f, (float)ry - 5.0f, 12.0f, 10.0f, 4.0f); g.fillRoundedRectangle(980.0f - 17.0f, (float)ry - 5.0f, 12.0f, 10.0f, 4.0f); }
        g.setColour(juce::Colour(th.panelBg)); g.fillRoundedRectangle(30.0f, 10.0f, 980.0f - 60.0f, 246.0f, 6.0f); g.setColour(juce::Colour(0xff475569)); g.drawRoundedRectangle(30.0f, 10.0f, 980.0f - 60.0f, 246.0f, 6.0f, 1.0f);
        g.setColour(juce::Colour(0xfff8fafc)); g.setFont(juce::FontOptions(20.0f, juce::Font::bold)); g.drawText("MS2K EMU", 44, 14, 110, 24, juce::Justification::centredLeft);
        g.setColour(juce::Colour(th.accent)); g.setFont(juce::FontOptions(18.0f, juce::Font::bold)); g.drawText("MS2000R", 156, 15, 110, 24, juce::Justification::centredLeft);
        g.setColour(juce::Colour(0xff94a3b8)); g.setFont(juce::FontOptions(10.5f, juce::Font::bold)); g.drawText("ANALOG MODELING SYNTHESIZER", 260, 18, 210, 20, juce::Justification::centredLeft);
        g.setColour(juce::Colour(0xff4ade80)); g.setFont(juce::FontOptions(11.0f, juce::Font::bold)); g.drawText(proc.statusMsg, 444, 15, 200, 22, juce::Justification::centredLeft);
        g.setColour(juce::Colour(0xff94a3b8)); g.setFont(juce::FontOptions(9.5f, juce::Font::bold)); g.drawText("MOD SEQUENCE / STEP KEYS (1 - 16)", 44, 202, 260, 14, juce::Justification::centredLeft);
        for (int st = 0; st < 16; ++st) {
            float lx = 44.0f + st * 56.0f + 22.0f, ly = 216.0f; bool on = proc.stepLedOn[st].load(std::memory_order_relaxed);
            g.setColour(on ? juce::Colour(0xffef4444) : juce::Colour(0xff331518)); g.fillEllipse(lx, ly, 8.0f, 5.0f);
            if (on) { g.setColour(juce::Colour(0x66f87171)); g.fillEllipse(lx - 2.0f, ly - 1.5f, 12.0f, 8.0f); }
        }
        const char* secNames[4] = { "EG 1 / EG 2 (ENVELOPE GENERATORS)", "LFO 1 / LFO 2 / EFFECTS / VIRTUAL PATCH", "OSC 1 / OSC 2 / MIXER / PORTAMENTO", "FILTER / AMP / ARPEGGIATOR" };
        for (int r = 0; r < 4; ++r) { float sy = 264.0f + r * 114.0f; g.setColour(juce::Colour(th.secBg)); g.fillRoundedRectangle(30.0f, sy, 920.0f, 106.0f, 5.0f); g.setColour(juce::Colour(0x6694a3b8)); g.drawRoundedRectangle(30.0f, sy, 920.0f, 106.0f, 5.0f, 1.0f); g.setColour(juce::Colour(th.accent)); g.setFont(juce::FontOptions(10.0f, juce::Font::bold)); g.drawText(secNames[r], 42, (int)sy + 3, 420, 14, juce::Justification::centredLeft); }
        g.restoreState();
    }
    void resized() override {
        float scale = (float)getWidth() / 980.0f;
        auto xf = juce::AffineTransform::scale(scale);
        for (auto* c : getChildren()) {
            if (dynamic_cast<juce::ResizableCornerComponent*>(c) == nullptr) c->setTransform(xf);
        }
        mutateBtn.setBounds(438, 15, 44, 22); rndBtn.setBounds(485, 15, 44, 22); abBtn.setBounds(532, 15, 42, 22); romsBtn.setBounds(577, 15, 42, 22); fxRackBtn.setBounds(622, 15, 40, 22); seqEditBtn.setBounds(665, 15, 42, 22); arpEditBtn.setBounds(710, 15, 42, 22); keysBtn.setBounds(755, 15, 42, 22); compactToggleBtn.setBounds(800, 15, 42, 22); recWavBtn.setBounds(845, 15, 44, 22); learnBtn.setBounds(892, 15, 38, 22); panicBtn.setBounds(933, 15, 28, 22); learnBtn.setButtonText("ML"); arpPanel.setBounds(30, 264, 920, 452); fxPanel.setBounds(30, 264, 920, 452); seqPanel.setBounds(30, 264, 920, 452); int ky = compactPresetMode ? 248 : 738; keybedFrame.setBounds(26, ky, 928, 108); pitchWheel.setBounds(38, ky + 8, 34, 82); modWheel.setBounds(78, ky + 8, 34, 82); pitchLbl.setBounds(36, ky + 90, 38, 14); modLbl.setBounds(76, ky + 90, 38, 14); octDownBtn.setBounds(118, ky + 12, 46, 36); octUpBtn.setBounds(118, ky + 54, 46, 36); midiKeyboard.setBounds(174, ky + 9, 772, 92);
        prevBtn.setBounds(44, 46, 24, 26); patchBox.setBounds(70, 46, 174, 26); patchBoxClickBtn.setBounds(70, 46, 174, 26); favQuickBtn.setBounds(246, 46, 38, 26); browserBtn.setBounds(286, 46, 65, 26); nextBtn.setBounds(354, 46, 30, 26); browserPanel.setBounds(30, 264, 920, 452);
        for (int b = 0; b < bankBtns.size(); ++b) bankBtns[b]->setBounds(44 + b * 43, 78, 39, 22);
        testBtn.setBounds(44, 106, 84, 24); importBtn.setBounds(132, 106, 112, 24); saveBtn.setBounds(248, 106, 74, 24); factoryBtn.setBounds(326, 106, 58, 24);
        lcdLabel.setBounds(402, 46, 534, 84); lcdScopeVu.setBounds(748, 52, 180, 72);
        for (int i = 0; i < 12 && i < panelBtns.size(); ++i) panelBtns[i]->setBounds(44 + i * 74, 142, 70, 24);
        for (int i = 12; i < panelBtns.size(); ++i) panelBtns[i]->setBounds(44 + (i - 12) * 74, 172, 70, 24);
        for (int st = 0; st < stepBtns.size(); ++st) stepBtns[st]->setBounds(44 + st * 56, 224, 52, 24);
        int cols = 8, w = 110;
        for (int i = 0; i < sliders.size(); ++i) { int r = i / cols, c = i % cols, x = 42 + c * (w + 2), y = 282 + r * 114; sliders[i]->setBounds(x + 23, y, 64, 64); labels[i]->setBounds(x, y + 64, w, 16); }
    }
private:
    void timerCallback() override {
        if (!isShowing()) return;

        if (arpPanel.isVisible()) {
            int curArp = proc.dawArpStep.load(std::memory_order_relaxed);
            for (int s = 0; s < arpStepBtns.size() && s < 8; ++s) {
                if (auto* pad = dynamic_cast<ProArpStepPad*>(arpStepBtns[s])) {
                    bool ph = (s == curArp);
                    if (pad->isCurrentPlayhead != ph) { pad->isCurrentPlayhead = ph; pad->repaint(); }
                }
            }
        }
        if (lastArpStateRev != proc.arpStateRev.load()) {
            lastArpStateRev = proc.arpStateRev.load();
            arpOnToggle.setToggleState(proc.arpEngineEnabled.load(), juce::dontSendNotification);
            arpLatchToggle.setToggleState(proc.arpEngineLatch.load(), juce::dontSendNotification);
            arpDawSyncToggle.setToggleState(proc.arpUseDawTempo.load(), juce::dontSendNotification);
            arpTypeBox.setSelectedId(proc.arpEngineType.load() + 1, juce::dontSendNotification);
            arpRangeBox.setSelectedId(proc.arpEngineRange.load() + 1, juce::dontSendNotification);
            arpResBox.setSelectedId(proc.arpEngineDiv.load() + 1, juce::dontSendNotification);
            arpLastStepBox.setSelectedId(proc.arpEngineLastStep.load(), juce::dontSendNotification);
            arpTempoSlider.setValue(proc.arpEngineTempo.load(), juce::dontSendNotification);
            arpGateSlider.setValue(proc.arpEngineGate.load(), juce::dontSendNotification);
            arpSwingSlider.setValue(proc.arpEngineSwing.load(), juce::dontSendNotification);
            uint8_t msk = proc.arpEngineMask.load();
            for (int st = 0; st < arpStepBtns.size() && st < 8; ++st) arpStepBtns[st]->setToggleState((msk & (1 << st)) != 0, juce::dontSendNotification);
            updateArpColors();
        }
        if (lastMenuRev != proc.menuRevision.load()) {
            rebuildPatchMenu();
            for (int i = 0; i < sliders.size() && i < 32; ++i)
                if (auto* rs = dynamic_cast<ResettableFxSlider*>(sliders[i])) rs->defaultVal = sliders[i]->getValue();
        }
        if (fxPanel.isVisible()) {
            juce::AudioParameterFloat* fxP[8] = { proc.fxDriveParam, proc.fxSubParam, proc.fxCrushParam, proc.fxWideParam, proc.fxTremParam, proc.fxChorusParam, proc.fxDelayParam, proc.fxReverbParam };
            for (int f = 0; f < 8 && f < fxSliders.size(); ++f) {
                if (fxP[f] && !fxSliders[f]->isMouseButtonDown()) {
                    float fv = fxP[f]->get();
                    if (std::abs((float)fxSliders[f]->getValue() - fv) > 0.002f) { fxSliders[f]->setValue(fv, juce::dontSendNotification); fxSliders[f]->repaint(); }
                }
            }
        }
        if (pitchWheel.isVisible() && proc.pitchParam && !pitchWheel.isMouseButtonDown() && std::abs(pitchWheel.value - proc.pitchParam->get()) > 0.002f) { pitchWheel.value = proc.pitchParam->get(); pitchWheel.repaint(); }
        if (modWheel.isVisible() && proc.modParam && !modWheel.isMouseButtonDown() && std::abs(modWheel.value - proc.modParam->get()) > 0.002f) { modWheel.value = proc.modParam->get(); modWheel.repaint(); }
        if (arpPanel.isVisible() && !arpTempoSlider.isMouseButtonDown() && proc.getDawBpm() >= 20.0 && std::abs(arpTempoSlider.getValue() - proc.getDawBpm()) > 0.4) arpTempoSlider.setValue(std::lround(proc.getDawBpm()), juce::dontSendNotification);
        for (int i = 0; i < sliders.size() && i < 32; ++i) { float v = proc.uiKnobTarget[i].load(std::memory_order_relaxed); if (!sliders[i]->isMouseButtonDown() && std::abs((float)sliders[i]->getValue() - v) > 0.0005f) { sliders[i]->setValue(v, juce::dontSendNotification); sliders[i]->repaint(); } }
                if (proc.statusMsg != lastSeenStatus) {
            lastSeenStatus = proc.statusMsg;
            lcdHoldTicks = 48;
            int colon = lastSeenStatus.indexOfChar(':');
            if (colon > 0) {
                lcdOvr0 = lastSeenStatus.substring(0, colon).trim().toUpperCase().substring(0, 16);
                lcdOvr1 = lastSeenStatus.substring(colon + 1).trim().toUpperCase().substring(0, 16);
            } else {
                lcdOvr0 = lastSeenStatus.toUpperCase().substring(0, 16);
                lcdOvr1 = lastSeenStatus.length() > 16 ? lastSeenStatus.substring(16).trim().toUpperCase().substring(0, 16) : "MS2000R READY";
            }
        }
        if (lcdHoldTicks > 0) {
            --lcdHoldTicks;
            lcdLabel.setText("  " + lcdOvr0 + "\n  " + lcdOvr1, juce::dontSendNotification);
        } else {
            lcdLabel.setText("  " + juce::String(proc.lcd0) + "\n  " + juce::String(proc.lcd1), juce::dontSendNotification);
        }
        int cur = proc.getCurrentProgram(); if (patchBox.getSelectedId() != cur + 1) patchBox.setSelectedId(cur + 1, juce::dontSendNotification);
        int curBank = cur / 16;
        bool isCurFav = favSet.count(cur) > 0;
        favQuickBtn.setColour(juce::TextButton::buttonColourId, isCurFav ? juce::Colour(0xffca8a04) : juce::Colour(0xff1e293b));
        for (int b = 0; b < bankBtns.size(); ++b) bankBtns[b]->setColour(juce::TextButton::buttonColourId, b == curBank ? juce::Colour(0xff0284c7) : juce::Colour(0xff1e293b));
        for (int st = 0; st < stepBtns.size(); ++st) stepBtns[st]->setColour(juce::TextButton::buttonColourId, proc.stepLedOn[st].load(std::memory_order_relaxed) ? juce::Colour(0xff991b1b) : juce::Colour(0xff1e293b));
        learnBtn.setColour(juce::TextButton::buttonColourId, proc.midiLearnActive.load() ? juce::Colour(0xffea580c) : juce::Colour(0xff1e293b)); recWavBtn.setColour(juce::TextButton::buttonColourId, proc.wavRecording.load() ? juce::Colour(0xffef4444) : juce::Colour(0xff7f1d1d));
        if (activeKnobHoldTicks > 0) --activeKnobHoldTicks;
        for (int i = 0; i < labels.size() && i < 32; ++i) {
            if (i == activeKnobIdx && activeKnobHoldTicks > 0) {
                int v127 = (int)std::lround(sliders[i]->getValue() * 127.0);
                labels[i]->setText(juce::String(v127), juce::dontSendNotification);
                labels[i]->setColour(juce::Label::textColourId, juce::Colour(0xff38bdf8));
            } else {
                labels[i]->setText(kVrNames[i], juce::dontSendNotification);
                labels[i]->setColour(juce::Label::textColourId, juce::Colour(0xffe2e8f0));
            }
        }
        repaint();
    }
    OneShotTooltipWindow tooltipWindow{this}; MS2KLookAndFeel lnf; MS2KRProcessor& proc; LcdScopeAndVu lcdScopeVu{proc}; juce::Label lcdLabel; juce::ComboBox patchBox, zoomBox, themeBox, userBankBox, cpuModeBox, delayDivBox; std::vector<juce::File> savedBankFiles;
    juce::TextButton prevBtn, nextBtn, patchBoxClickBtn, favQuickBtn, brAddFavBtn, compactToggleBtn, recWavBtn, panicBtn, browserBtn, fxRackBtn, fxCloseBtn, fxBypassBtn, fxResetBtn, brCloseBtn, brOpenFolderBtn, brInitBtn, brSaveUserBtn, brSaveBankBtn, brDelBankBtn, brClearSearchBtn, testBtn,  importBtn, saveBtn, factoryBtn, learnBtn, arpEditBtn, mutateBtn, rndBtn, abBtn, romsBtn, seqEditBtn, keysBtn, seqCloseBtn, seqOnToggle, seqClrBtn, seqRndBtn; ArpOverlayPanel seqPanel, browserPanel, fxPanel; juce::Label fxTitle, uniLabel; ResettableFxSlider uniSlider{0.0, juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight}; juce::OwnedArray<juce::TextButton> brCatBtns; juce::OwnedArray<juce::Slider> fxSliders; juce::OwnedArray<juce::Label> fxLbls; juce::OwnedArray<juce::TextButton> fxSingleResetBtns; juce::Label brTitle; juce::TextEditor brSearchBox; juce::OwnedArray<juce::TextButton> brBankTabs, brPatchTiles; std::vector<int> brVisibleIndices; int brSelectedBank = -1, brPageOffset = 0; std::set<int> favSet; juce::Label seqTitle; juce::ComboBox seqTrackBox; juce::OwnedArray<juce::Slider> seqStepSliders; juce::OwnedArray<juce::Label> seqStepLbls; ProKeyboard midiKeyboard{proc.keyboardState}; ProKeybedFrame keybedFrame; PerformanceWheel pitchWheel{true}, modWheel{false}; juce::TextButton octDownBtn, octUpBtn; juce::Label pitchLbl, modLbl; int kbBaseNote = 48; ArpOverlayPanel arpPanel; juce::TextButton arpDawSyncToggle, arpLockToggle, fxLockBtn; juce::Label macro1Lbl, macro2Lbl; ResettableFxSlider macroBuildSlider{0.0, juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight}, macroSpaceSlider{0.0, juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight}; juce::Label arpTitle, arpTempoLbl, arpGateLbl, arpSwingLbl, arpStepsLbl; juce::TextButton arpCloseBtn, arpOnToggle, arpLatchToggle; juce::ComboBox arpTypeBox, arpRangeBox, arpResBox, arpLastStepBox; juce::Slider arpTempoSlider, arpGateSlider, arpSwingSlider; juce::OwnedArray<juce::TextButton> arpStepBtns; juce::OwnedArray<juce::TextButton> arpToolBtns; std::unique_ptr<juce::FileChooser> chooser; bool compactPresetMode = false; int lastMenuRev = 0, lastKnobRev = 0, lastArpStateRev = 0, activeKnobIdx = -1, activeKnobHoldTicks = 0, lcdHoldTicks = 0, tipAutoHideTicks = 0; juce::String lastSeenStatus, lcdOvr0, lcdOvr1;
    juce::OwnedArray<juce::TextButton> bankBtns, panelBtns, stepBtns; juce::OwnedArray<juce::Slider> sliders; juce::OwnedArray<juce::Label> labels;
};
juce::AudioProcessorEditor* MS2KRProcessor::createEditor() { return new MS2KREditor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new MS2KRProcessor(); }
