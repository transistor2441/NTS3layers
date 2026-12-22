// NTS-3 Layers - turns the Korg NTS-3 kaoss pad into a 4-layer MIDI controller for the MPC.
//
// MIDI in (from the track) : CC 12 pad X, 13 pad Y, 14 depth, 102 touch, 15 mute.
// Layer change             : FX1..4 select / freeze / on-off CCs, or Program Change (program modulo 4),
//                            or the "Layer" control on screen / Q-Link.
// MIDI out                 : each layer has its own channel and CC numbers, sent through an ALSA sequencer
//                            port, because the MPC discards MIDI sent the regular plugin way.
// Makes no sound. MIT licence.

#include "mpc_plugin.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#if defined(__linux__)
#include <dlfcn.h>
#endif

namespace {

constexpr int kLayers = 4, kControls = 5;      // X, Y, Depth, Touch, Mute
const char* const kControlNames[kControls] = {"X CC", "Y CC", "Depth CC", "Touch CC", "Mute CC"};
const int kDefaultCc[kLayers][kControls] = {
    {20, 21, 22, 23, 24}, {40, 41, 42, 43, 44}, {52, 53, 54, 55, 56}, {85, 86, 87, 88, 89}};

enum ParamIndex { kSend = 0, kLayer, kSwitchBy, kPort, kLastCc, kLastPc, kFxCc, kFirstLayer };
constexpr int kPerLayer = 1 + kControls;       // channel + CCs
inline int channelParam(int l) { return kFirstLayer + l * kPerLayer; }
inline int ccParam(int l, int c) { return channelParam(l) + 1 + c; }

struct SeqEvent                                 // snd_seq_event_t (stable ALSA ABI)
{
    uint8_t type, flags, tag, queue;
    uint32_t time[2];
    uint8_t srcClient, srcPort, dstClient, dstPort;
    uint8_t channel, unused[3];
    uint32_t param;
    int32_t value;
};
static_assert(sizeof(SeqEvent) == 28, "snd_seq_event_t layout");

class MidiPort
{
public:
    ~MidiPort() { close(); }
    bool ok() const { return seq_ != nullptr; }
    void open(const char* name)
    {
#if defined(__linux__)
        if (tried_) return;
        tried_ = true;
        lib_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) return;
        auto open  = (int (*)(void**, const char*, int, int))dlsym(lib_, "snd_seq_open");
        auto label = (int (*)(void*, const char*))dlsym(lib_, "snd_seq_set_client_name");
        auto port  = (int (*)(void*, const char*, unsigned, unsigned))dlsym(lib_, "snd_seq_create_simple_port");
        out_   = (int (*)(void*, SeqEvent*))dlsym(lib_, "snd_seq_event_output_direct");
        close_ = (int (*)(void*))dlsym(lib_, "snd_seq_close");
        if (!open || !label || !port || !out_ || !close_) return;
        void* s = nullptr;
        if (open(&s, "default", 1 /*OUTPUT*/, 1 /*NONBLOCK*/) < 0) return;
        label(s, name);
        port_ = port(s, name, (1u << 0) | (1u << 5), (1u << 1) | (1u << 17) | (1u << 20));
        if (port_ < 0) { close_(s); return; }
        seq_ = s;
#else
        (void)name;
#endif
    }
    void cc(int channel, int number, int value)
    {
        if (!seq_) return;
        SeqEvent e;
        std::memset(&e, 0, sizeof e);
        e.type = 10; e.queue = 253;             // CONTROLLER, direct delivery
        e.srcPort = (uint8_t)port_;
        e.dstClient = 254; e.dstPort = 253;     // to every subscriber
        e.channel = (uint8_t)channel; e.param = (uint32_t)number; e.value = value;
        out_(seq_, &e);
    }
private:
    void close()
    {
#if defined(__linux__)
        if (seq_) close_(seq_);
        seq_ = nullptr;
        if (lib_) dlclose(lib_);
        lib_ = nullptr;
#endif
    }
    void *lib_ = nullptr, *seq_ = nullptr;
    int (*out_)(void*, SeqEvent*) = nullptr;
    int (*close_)(void*) = nullptr;
    int port_ = -1;
    bool tried_ = false;
};

mpc::Param hidden(mpc::Param p) { p.automatable = false; return p; }   // keeps it out of MIDI Learn

} // namespace

class Nts3Layers : public mpc::Plugin
{
public:
    Nts3Layers() : mpc::Plugin(makeInfo())
    {
        addParam(hidden(mpc::choiceParam("send", "Send", {"All", "X", "Y", "Depth", "Touch", "Mute"}, 0)));
        addParam(mpc::choiceParam("layer", "Layer", {"FX1", "FX2", "FX3", "FX4"}, 0));
        addParam(hidden(mpc::choiceParam("switchby", "Switch By", {"Both", "FX Btn", "Program"}, 1)));
        addParam(hidden(mpc::choiceParam("port", "MIDI Port", {"FAILED", "OK"}, 0)));
        std::vector<std::string> nums{"-"};
        for (int i = 0; i < 128; ++i) nums.push_back(std::to_string(i));
        addParam(hidden(mpc::choiceParam("lastcc", "Last CC In", nums, 0)));
        addParam(hidden(mpc::choiceParam("lastpc", "Last PC In", nums, 0)));
        addParam(hidden(mpc::choiceParam("fxcc", "FX CC In", nums, 0)));
        for (int l = 0; l < kLayers; ++l)
        {
            const std::string n = std::to_string(l + 1);
            addParam(hidden(mpc::intParam(("ch" + n).c_str(), ("FX" + n + " Channel").c_str(), 1, 16, 1)));
            for (int c = 0; c < kControls; ++c)
                addParam(hidden(mpc::intParam(("cc" + n + "_" + std::to_string(c)).c_str(),
                                              ("FX" + n + " " + kControlNames[c]).c_str(), 0, 127, kDefaultCc[l][c])));
        }
    }

    ~Nts3Layers() override
    {
        quit_ = true;
        if (ui_.joinable()) ui_.join();
    }

    void prepare(double sampleRate, int) override
    {
        rate_ = sampleRate > 0 ? sampleRate : 44100.0;
        port_.open("NTS-3 Layers");
        if (!ui_.joinable()) ui_ = std::thread([this] { uiLoop(); });
    }

    void process(mpc::ProcessContext& ctx) override
    {
        for (int i = 0; i < ctx.numMidiEvents; ++i) handle(ctx.midi[i]);
        guard_ = guard_ > ctx.numFrames ? guard_ - ctx.numFrames : 0;
    }

private:
    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name = "NTS-3 Layers"; info.vendor = "transistor2441";
        info.uniqueId = MPC_FOURCC(kUid[0], kUid[1], kUid[2], kUid[3]);
        info.version = 1020; info.isInstrument = true;
        info.numInputs = 0; info.numOutputs = 2;
        return info;
    }
    static constexpr char kUid[5] = "Ko2r";

    static int controlOf(int cc)
    {
        switch (cc) { case 12: return 0; case 13: return 1; case 14: return 2; case 102: return 3; case 15: return 4; }
        return -1;
    }

    // Layer named by an FX1..4 message, or -1. Touch CCs (104, 108...) are ignored: they follow the pad.
    static int layerOf(int cc)
    {
        if (cc >= 80 && cc <= 83) return cc - 80;                    // effect type changed
        if (cc >= 104 && cc <= 119)
        {
            const int kind = (cc - 104) % 4, fx = (cc - 104) / 4;
            if (kind == 1 || kind == 2) return fx;                   // freeze, on/off: engaging and releasing
                                                                     // both mean that FX button is being pressed
        }
        return -1;
    }

    void selectLayer(int l) { setNormalised(kLayer, (float)l / (kLayers - 1)); layerChanged_ = true; }

    void handle(const mpc::MidiEvent& e)
    {
        const int by = getInt(kSwitchBy);
        if (e.isProgramChange())
        {
            lastPc_ = e.data[1];
            if (by != 1) { selectLayer(e.data[1] % kLayers); guard_ = (int)(rate_ * 0.25); }
            return;
        }
        if (!e.isController()) return;
        const int cc = e.controller(), value = e.controllerValue();
        lastCc_ = cc;
        const int fx = layerOf(cc);
        if (fx >= 0)
        {
            fxCc_ = cc;
            // A new program may also report the state of all four FX: the program number wins.
            if (by != 2 && guard_ == 0) selectLayer(fx);
            return;
        }
        const int c = controlOf(cc);
        if (c < 0) return;
        int l = getInt(kLayer);
        if (c >= 3)                                                  // touch, mute: release where it was pressed
        {
            int& held = held_[c - 3];
            if (value >= 64) held = l;
            else if (held >= 0) { l = held; held = -1; }
        }
        const int send = getInt(kSend);
        if (send != 0 && send != c + 1) return;
        port_.cc(getInt(channelParam(l)) - 1, getInt(ccParam(l, c)), value);
    }

    // Screen updates, away from the audio thread.
    void show(int index, float norm)
    {
        if (std::fabs(getNormalised(index) - norm) < 1e-4f) return;
        setNormalised(index, norm);
        notifyHostParameterChanged(index);
    }
    void uiLoop()
    {
        while (!quit_)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (layerChanged_.exchange(false)) notifyHostParameterChanged(kLayer);
            show(kPort, port_.ok() ? 1.0f : 0.0f);
            show(kLastCc, (float)(lastCc_ + 1) / 128.0f);
            show(kLastPc, (float)(lastPc_ + 1) / 128.0f);
            show(kFxCc, (float)(fxCc_ + 1) / 128.0f);
        }
    }

    MidiPort port_;
    std::thread ui_;
    std::atomic<bool> quit_{false}, layerChanged_{false};
    std::atomic<int> lastCc_{-1}, lastPc_{-1}, fxCc_{-1};
    int held_[2] = {-1, -1};
    int guard_ = 0;
    double rate_ = 44100.0;
};

MPC_PLUGIN_ENTRY(Nts3Layers)
