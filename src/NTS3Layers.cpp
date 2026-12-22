// NTS-3 Layers - turns the Korg NTS-3 kaoss pad into a 4-layer MIDI controller for the MPC.
//
// MIDI in                  : the plugin looks for the NTS-3 on the ALSA sequencer and listens to it directly, so
//                            no track input or monitoring is involved. Without it, the track's MIDI is used.
//                            CC 12 pad X, 13 pad Y, 14 depth, 102 touch, 15 mute.
// MIDI out                 : each layer has its own channel and CC numbers, sent through an ALSA sequencer
//                            port, because the MPC discards MIDI sent the regular plugin way.
// Makes no sound. MIT licence.

#include "mpc_plugin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <dlfcn.h>
#include <poll.h>
#endif

namespace {

constexpr int kLayers = 4, kControls = 5;      // X, Y, Depth, Touch, Mute
const char* const kControlNames[kControls] = {"X CC", "Y CC", "Depth CC", "Touch CC", "Mute CC"};
const int kDefaultCc[kLayers][kControls] = {
    {20, 21, 22, 23, 24}, {40, 41, 42, 43, 44}, {52, 53, 54, 55, 56}, {85, 86, 87, 88, 89}};

enum ParamIndex { kSend = 0, kLayer, kSwitchBy, kPort, kLastCc, kLastPc, kFxCc, kFirstLayer };
constexpr int kPerLayer = 1 + kControls;       // channel + CCs
constexpr int kInput = kFirstLayer + kLayers * kPerLayer, kLog = kInput + 1;   // appended: order is permanent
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

struct Source { int client, port; std::string name; };

// One ALSA sequencer client: an output port the MPC lists as a MIDI input, and a private input port that
// listens to the NTS-3. Every call is made by the plugin's worker thread. libasound is loaded at run time.
class MidiPort
{
public:
    ~MidiPort() { close(); }
    bool ok() const { return seq_ != nullptr; }
    bool canListen() const { return ok() && inPort_ >= 0; }

    void open(const char* name)
    {
#if defined(__linux__)
        lib_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) return;
        int (*open)(void**, const char*, int, int) = nullptr;
        int (*label)(void*, const char*) = nullptr;
        int (*port)(void*, const char*, unsigned, unsigned) = nullptr;
        if (!(get(open, "open") && get(label, "set_client_name") && get(port, "create_simple_port")
              && get(out_, "event_output_direct") && get(close_, "close"))) return;
        void* s = nullptr;
        if (open(&s, "default", 3 /*DUPLEX*/, 1 /*NONBLOCK*/) < 0) return;
        label(s, name);
        outPort_ = port(s, name, kRead | kSubsRead, (1u << 1) | (1u << 17) | (1u << 20));
        if (outPort_ < 0) { close_(s); return; }
        seq_ = s;
        const bool listen = get(in_, "event_input") && get(pollfds_, "poll_descriptors") && get(connect_, "connect_from")
            && get(ciNew_, "client_info_malloc") && get(ciFree_, "client_info_free") && get(ciSet_, "client_info_set_client")
            && get(ciGet_, "client_info_get_client") && get(ciName_, "client_info_get_name") && get(ciType_, "client_info_get_type")
            && get(ciNext_, "query_next_client")
            && get(piNew_, "port_info_malloc") && get(piFree_, "port_info_free") && get(piSetC_, "port_info_set_client")
            && get(piSetP_, "port_info_set_port") && get(piGet_, "port_info_get_port") && get(piName_, "port_info_get_name")
            && get(piCaps_, "port_info_get_capability") && get(piNext_, "query_next_port");
        // Not open to subscriptions by others, so it does not appear among the MPC's MIDI outputs.
        if (listen) inPort_ = port(s, "NTS-3 listener", kWrite | kNoExport, (1u << 1) | (1u << 20));
#else
        (void)name;
#endif
    }

    // Every readable port of a hardware (kernel) client.
    std::vector<Source> hardwareInputs()
    {
        std::vector<Source> found;
        if (!canListen()) return found;
        void *ci = nullptr, *pi = nullptr;
        if (ciNew_(&ci) < 0) return found;
        if (piNew_(&pi) < 0) { ciFree_(ci); return found; }
        ciSet_(ci, -1);
        while (ciNext_(seq_, ci) >= 0)
        {
            if (ciType_(ci) != 2 /*KERNEL*/) continue;
            const int client = ciGet_(ci);
            const std::string name = text(ciName_(ci));
            piSetC_(pi, client);
            piSetP_(pi, -1);
            while (piNext_(seq_, pi) >= 0)
                if ((piCaps_(pi) & (kRead | kSubsRead)) == (kRead | kSubsRead))
                    found.push_back({client, piGet_(pi), name + " / " + text(piName_(pi))});
        }
        piFree_(pi);
        ciFree_(ci);
        return found;
    }

    // 0 = connected, -16 (EBUSY) = was already connected, other negative = refused.
    int listenTo(const Source& s) { return connect_(seq_, inPort_, s.client, s.port); }

    void wait(int ms)
    {
#if defined(__linux__)
        if (canListen())
        {
            struct pollfd fds[4];
            const int n = pollfds_(seq_, fds, 4, POLLIN);
            if (n > 0) { ::poll(fds, (nfds_t)n, ms); return; }
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    // Next incoming event, or nullptr.
    const SeqEvent* read()
    {
        if (!canListen()) return nullptr;
        SeqEvent* e = nullptr;
        return in_(seq_, &e) >= 0 ? e : nullptr;
    }

    bool cc(int channel, int number, int value)
    {
        if (!seq_) return false;
        SeqEvent e;
        std::memset(&e, 0, sizeof e);
        e.type = 10; e.queue = 253;             // CONTROLLER, direct delivery
        e.srcPort = (uint8_t)outPort_;
        e.dstClient = 254; e.dstPort = 253;     // to every subscriber
        e.channel = (uint8_t)channel; e.param = (uint32_t)number; e.value = value;
        return out_(seq_, &e) >= 0;
    }

private:
    static constexpr unsigned kRead = 1u << 0, kWrite = 1u << 1, kSubsRead = 1u << 5, kNoExport = 1u << 7;
    static std::string text(const char* s) { return s ? s : ""; }

    template <typename F> bool get(F& f, const char* name)
    {
#if defined(__linux__)
        f = reinterpret_cast<F>(dlsym(lib_, (std::string("snd_seq_") + name).c_str()));
#endif
        return f != nullptr;
    }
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
    int outPort_ = -1, inPort_ = -1;
    int (*out_)(void*, SeqEvent*) = nullptr;
    int (*close_)(void*) = nullptr;
    int (*in_)(void*, SeqEvent**) = nullptr;
    int (*pollfds_)(void*, struct pollfd*, unsigned, short) = nullptr;
    int (*connect_)(void*, int, int, int) = nullptr;
    int (*ciNew_)(void**) = nullptr;
    void (*ciFree_)(void*) = nullptr;
    void (*ciSet_)(void*, int) = nullptr;
    int (*ciGet_)(const void*) = nullptr;
    const char* (*ciName_)(void*) = nullptr;
    int (*ciType_)(const void*) = nullptr;
    int (*ciNext_)(void*, void*) = nullptr;
    int (*piNew_)(void**) = nullptr;
    void (*piFree_)(void*) = nullptr;
    void (*piSetC_)(void*, int) = nullptr;
    void (*piSetP_)(void*, int) = nullptr;
    int (*piGet_)(const void*) = nullptr;
    const char* (*piName_)(const void*) = nullptr;
    unsigned (*piCaps_)(const void*) = nullptr;
    int (*piNext_)(void*, void*) = nullptr;
};

// Content/nts3-log.txt: what the NTS-3 sends and what the plugin answers. Worker thread only.
class Log
{
public:
    ~Log() { set(false); }
    bool on() const { return file_ != nullptr; }
    void set(bool wanted)
    {
        if (wanted == wanted_) return;
        wanted_ = wanted;
        if (file_) std::fclose(file_);
        file_ = wanted ? std::fopen(mpc::contentPath("nts3-log.txt").c_str(), "w") : nullptr;
        lines_ = 0;
        start_ = std::chrono::steady_clock::now();
    }
    void line(const char* format, ...)
    {
        if (!file_ || ++lines_ > 50000) return;
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
        std::fprintf(file_, "%9.3f  ", t);
        va_list a;
        va_start(a, format);
        std::vfprintf(file_, format, a);
        va_end(a);
        std::fputc('\n', file_);
        std::fflush(file_);
    }
private:
    FILE* file_ = nullptr;
    bool wanted_ = false;
    int lines_ = 0;
    std::chrono::steady_clock::time_point start_;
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
        addParam(hidden(mpc::choiceParam("input", "NTS-3 In", {"None", "Track", "Direct"}, 0)));
        addParam(hidden(mpc::boolParam("log", "Log", false)));
    }

    ~Nts3Layers() override
    {
        quit_ = true;
        if (worker_.joinable()) worker_.join();
    }

    void prepare(double, int) override
    {
        if (!worker_.joinable()) worker_ = std::thread([this] { work(); });
    }

    // Audio thread: only hands the track's MIDI to the worker.
    void process(mpc::ProcessContext& ctx) override
    {
        for (int i = 0; i < ctx.numMidiEvents; ++i)
        {
            const unsigned w = write_.load(std::memory_order_relaxed);
            if (w - read_.load(std::memory_order_acquire) >= queue_.size()) return;
            const mpc::MidiEvent& e = ctx.midi[i];
            queue_[w % queue_.size()] = {e.data[0], e.data[1], e.data[2]};
            write_.store(w + 1, std::memory_order_release);
        }
    }

private:
    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name = "NTS-3 Layers"; info.vendor = "transistor2441";
        info.uniqueId = MPC_FOURCC(kUid[0], kUid[1], kUid[2], kUid[3]);
        info.version = 1100; info.isInstrument = true;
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

    using Clock = std::chrono::steady_clock;

    void selectLayer(int l)
    {
        log_.line("     couche FX%d", l + 1);
        setNormalised(kLayer, (float)l / (kLayers - 1));
        notifyHostParameterChanged(kLayer);
    }

    void programChange(int program)
    {
        lastPc_ = program;
        if (getInt(kSwitchBy) == 1) return;
        selectLayer(program % kLayers);
        guard_ = Clock::now() + std::chrono::milliseconds(250);
    }

    void controlChange(int cc, int value)
    {
        lastCc_ = cc;
        const int fx = layerOf(cc);
        if (fx >= 0)
        {
            fxCc_ = cc;
            // A new program may also report the state of all four FX: the program number wins.
            if (getInt(kSwitchBy) != 2 && Clock::now() >= guard_) selectLayer(fx);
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
        const int channel = getInt(channelParam(l)), number = getInt(ccParam(l, c));
        const bool sent = port_.cc(channel - 1, number, value);
        log_.line("     -> canal %d CC %d = %d%s", channel, number, value, sent ? "" : "  (port absent, non envoye)");
    }

    // ----- worker thread: all MIDI, the log and the screen ---------------------------------------------------
    void work()
    {
        port_.open("NTS-3 Layers");
        auto nextScan = Clock::now(), nextScreen = nextScan;
        while (!quit_)
        {
            port_.wait(5);
            const auto now = Clock::now();
            if (getBool(kLog) != logWanted_) { logWanted_ = !logWanted_; log_.set(logWanted_); known_ = "?"; nextScan = now; }
            if (now >= nextScan) { scan(); nextScan = now + std::chrono::seconds(1); }
            for (int i = 0; i < 256; ++i)
            {
                const SeqEvent* e = port_.read();
                if (!e) break;
                direct(*e);
            }
            track();
            if (now >= nextScreen) { screen(); nextScreen = now + std::chrono::milliseconds(50); }
        }
    }

    // Finds the NTS-3 again after it is plugged in or out.
    void scan()
    {
        std::string all;
        bool connected = false;
        for (const Source& s : port_.hardwareInputs())
        {
            std::string lower = s.name;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
            const bool nts3 = lower.find("nts-3") != std::string::npos || lower.find("kaoss") != std::string::npos;
            int result = 1;
            if (nts3)
            {
                result = port_.listenTo(s);
                if (result == -16) result = 0;
                if (result == 0) connected = true;
            }
            char line[64];
            std::snprintf(line, sizeof line, "%d:%d ", s.client, s.port);
            all += std::string("\n             ") + line + s.name;
            if (nts3) { std::snprintf(line, sizeof line, result == 0 ? "  [ecoute]" : "  [refus %d]", result); all += line; }
        }
        direct_ = connected;
        if (all == known_) return;
        known_ = all;
        log_.line("port de sortie %s, ecoute %s, entrees MIDI materielles :%s", port_.ok() ? "OK" : "ABSENT",
                  port_.canListen() ? "possible" : "impossible", all.empty() ? " aucune" : all.c_str());
    }

    void direct(const SeqEvent& e)
    {
        const int ch = e.channel + 1, value = (int)e.value;
        switch (e.type)
        {
            case 10: log_.line("NTS-3 canal %d CC %u = %d", ch, (unsigned)e.param, value); controlChange((int)e.param, value); break;
            case 11: log_.line("NTS-3 canal %d Program Change %d", ch, value); programChange(value & 127); break;
            case 36: case 42: break;                                 // clock, active sensing: constant, not logged
            case 130:                                                // SysEx: length, then a packed pointer
            {
                const uint8_t* raw = &e.channel;
                uint32_t n = 0;
                const uint8_t* bytes = nullptr;
                std::memcpy(&n, raw, 4);
                std::memcpy(&bytes, raw + 4, sizeof bytes);
                std::string hex;
                char b[4];
                for (uint32_t i = 0; bytes && i < n && i < 48; ++i) { std::snprintf(b, sizeof b, " %02X", bytes[i]); hex += b; }
                log_.line("NTS-3 SysEx %u octets%s", (unsigned)n, hex.c_str());
                break;
            }
            default: log_.line("NTS-3 evenement type %d canal %d param %u valeur %d", e.type, ch, (unsigned)e.param, value);
        }
    }

    void track()
    {
        unsigned r = read_.load(std::memory_order_relaxed);
        while (r != write_.load(std::memory_order_acquire))
        {
            const std::array<uint8_t, 3> m = queue_[r % queue_.size()];
            read_.store(++r, std::memory_order_release);
            fromTrack_ = true;
            log_.line("piste %02X %d %d%s", m[0], m[1], m[2], direct_ ? "  (ignore : ecoute directe)" : "");
            if (direct_) continue;                                   // the same message already came directly
            if ((m[0] & 0xF0) == 0xB0) controlChange(m[1], m[2]);
            if ((m[0] & 0xF0) == 0xC0) programChange(m[1]);
        }
    }

    void show(int index, float norm)
    {
        if (std::fabs(getNormalised(index) - norm) < 1e-4f) return;
        setNormalised(index, norm);
        notifyHostParameterChanged(index);
    }
    void screen()
    {
        show(kPort, port_.ok() ? 1.0f : 0.0f);
        show(kInput, direct_ ? 1.0f : fromTrack_ ? 0.5f : 0.0f);
        show(kLastCc, (float)(lastCc_ + 1) / 128.0f);
        show(kLastPc, (float)(lastPc_ + 1) / 128.0f);
        show(kFxCc, (float)(fxCc_ + 1) / 128.0f);
    }

    std::array<std::array<uint8_t, 3>, 1024> queue_{};
    std::atomic<unsigned> write_{0}, read_{0};
    std::atomic<bool> quit_{false};
    std::thread worker_;

    // Worker thread only.
    MidiPort port_;
    Log log_;
    std::string known_ = "?";
    bool direct_ = false, fromTrack_ = false, logWanted_ = false;
    int lastCc_ = -1, lastPc_ = -1, fxCc_ = -1;
    int held_[2] = {-1, -1};
    Clock::time_point guard_{};
};

MPC_PLUGIN_ENTRY(Nts3Layers)
