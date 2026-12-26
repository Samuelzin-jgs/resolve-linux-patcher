#include <chrono>
// OpenFX effects for DaVinci Resolve that run VapourSynth filters: QTGMC,
// NNEDI3 and one effect per filter of the catalog (Hybrid's plugins and
// scripts).  The filtering runs in rlp_vs_server.py, one process per effect
// instance over a socketpair, so a crash there cannot take Resolve down; source
// frames are fetched from the host only when VapourSynth asks for them.
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <dlfcn.h>

#include "ofxsImageEffect.h"

extern char** environ;

#define kGrouping "resolve-linux-patcher"
#define kIdPrefix "io.github.samuelzin-jgs.rlp."

namespace {

const char* const kPresets[] = { "Placebo", "Very Slow", "Slower", "Slow", "Medium", "Fast",
                                 "Faster", "Very Fast", "Super Fast", "Ultra Fast", "Draft" };
const char* const kFormats[] = { "YUV444P16", "YUV420P16", "YUV444P8", "YUV420P8",
                                 "YUV444PS", "RGB48", "RGBS", "GRAY16" };

// ---------------------------------------------------------------- CUDA
// With CUDA render Resolve hands device memory: copy only what the worker
// needs, instead of the host copying whole frames in and out. libcuda is
// opened at run time, so the plugin needs no CUDA toolkit and still loads
// (CPU only) without an NVIDIA driver.
struct CuMemcpy2D { // CUDA_MEMCPY2D
    size_t srcXInBytes, srcY;
    int srcMemoryType;
    const void* srcHost;
    unsigned long long srcDevice;
    void* srcArray;
    size_t srcPitch;
    size_t dstXInBytes, dstY;
    int dstMemoryType;
    void* dstHost;
    unsigned long long dstDevice;
    void* dstArray;
    size_t dstPitch;
    size_t WidthInBytes, Height;
};
static_assert(sizeof(CuMemcpy2D) == 128, "CUDA_MEMCPY2D layout");
enum { kCuHost = 1, kCuDevice = 2 };

struct Cuda {
    int (*init)(unsigned) = nullptr;
    int (*ctxGetCurrent)(void**) = nullptr;
    int (*primaryRetain)(void**, int) = nullptr;
    int (*ctxSetCurrent)(void*) = nullptr;
    int (*memcpy2DAsync)(const CuMemcpy2D*, void*) = nullptr;
    int (*streamSync)(void*) = nullptr;
    int (*hostAlloc)(void**, size_t) = nullptr;
    int (*hostFree)(void*) = nullptr;
    bool ok = false;

    Cuda()
    {
        void* h = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!h) return;
        init = reinterpret_cast<int (*)(unsigned)>(dlsym(h, "cuInit"));
        ctxGetCurrent = reinterpret_cast<int (*)(void**)>(dlsym(h, "cuCtxGetCurrent"));
        primaryRetain = reinterpret_cast<int (*)(void**, int)>(dlsym(h, "cuDevicePrimaryCtxRetain"));
        ctxSetCurrent = reinterpret_cast<int (*)(void*)>(dlsym(h, "cuCtxSetCurrent"));
        memcpy2DAsync = reinterpret_cast<int (*)(const CuMemcpy2D*, void*)>(dlsym(h, "cuMemcpy2DAsync_v2"));
        streamSync = reinterpret_cast<int (*)(void*)>(dlsym(h, "cuStreamSynchronize"));
        hostAlloc = reinterpret_cast<int (*)(void**, size_t)>(dlsym(h, "cuMemAllocHost_v2"));
        hostFree = reinterpret_cast<int (*)(void*)>(dlsym(h, "cuMemFreeHost"));
        ok = init && ctxGetCurrent && primaryRetain && ctxSetCurrent && memcpy2DAsync && streamSync && hostAlloc &&
             hostFree && init(0) == 0;
    }

    // The host's context is normally current on its render thread; if not, device 0's primary one.
    bool bind()
    {
        void* c = nullptr;
        if (ctxGetCurrent(&c) == 0 && c) return true;
        return primaryRetain(&c, 0) == 0 && ctxSetCurrent(c) == 0;
    }

    // Rows of bytes between host and device memory, queued on the stream.
    bool copy(void* dst, size_t dpitch, bool dstDev, const void* src, size_t spitch, bool srcDev, size_t width,
              size_t height, void* stream)
    {
        CuMemcpy2D m {};
        m.srcMemoryType = srcDev ? kCuDevice : kCuHost;
        if (srcDev)
            m.srcDevice = reinterpret_cast<unsigned long long>(src);
        else
            m.srcHost = src;
        m.srcPitch = spitch;
        m.dstMemoryType = dstDev ? kCuDevice : kCuHost;
        if (dstDev)
            m.dstDevice = reinterpret_cast<unsigned long long>(dst);
        else
            m.dstHost = dst;
        m.dstPitch = dpitch;
        m.WidthInBytes = width;
        m.Height = height;
        return memcpy2DAsync(&m, stream) == 0;
    }

    bool sync(void* stream) { return streamSync(stream) == 0; }
};

Cuda& cuda()
{
    static Cuda c;
    return c;
}

// Page-locked host memory: copies to and from the GPU run at full speed,
// several times faster than from ordinary memory.
class Pinned
{
public:
    ~Pinned()
    {
        if (m_P) cuda().hostFree(m_P);
    }
    float* get(size_t floats)
    {
        if (floats > m_N) {
            if (m_P) cuda().hostFree(m_P);
            void* p = nullptr;
            m_P = cuda().hostAlloc(&p, floats * sizeof(float)) == 0 ? static_cast<float*>(p) : nullptr;
            m_N = m_P ? floats : 0;
        }
        return m_P;
    }

private:
    float* m_P = nullptr;
    size_t m_N = 0;
};

std::string logPath()
{
    const char* home = getenv("HOME");
    return std::string(home ? home : "/tmp") + "/.cache/rlp-vsofx.log";
}

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...)
{
    FILE* f = fopen(logPath().c_str(), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

std::string scriptPath()
{
    Dl_info info;
    if (!dladdr(reinterpret_cast<void*>(&logPath), &info) || !info.dli_fname) return "";
    std::string dir = info.dli_fname;
    return dir.substr(0, dir.rfind('/')) + "/../Resources/rlp_vs_server.py";
}

std::string runtimeDir()
{
    if (const char* d = getenv("RLP_VS_DIR")) return d;
    const char* home = getenv("HOME");
    return std::string(home ? home : "") + "/.local/share/resolve-linux-patcher/vapoursynth";
}

std::string jsonStr(const std::string& v)
{
    std::string o = "\"";
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += char(c);
        } else if (c < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else {
            o += char(c);
        }
    }
    return o + "\"";
}

// Start the worker with python3 from a clean environment (Resolve's points at
// its own libraries).  fd: the child's stdin/stdout, or -1 for none.
// Run a command and wait; its exit status, or -1.
int runWait(std::vector<std::string> args)
{
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(&a[0]);
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, logPath().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_addopen(&fa, 2, logPath().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    pid_t pid;
    int st = -1;
    const int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// All workers run in rlp-vs.slice, whose MemoryHigh brakes them together (not
// Resolve). No swap for them: braking into swap fills it, and then oomd kills
// Resolve, the biggest unit it may kill. Created on first use with 4 GB;
// false if there is no systemd.
bool workerSlice()
{
    static int ok = -1;
    if (ok >= 0) return ok;
    const char* home = getenv("HOME");
    if (!home) {
        ok = 0;
        return false;
    }
    const std::string dir = std::string(home) + "/.config/systemd/user", path = dir + "/rlp-vs.slice";
    if (access(path.c_str(), R_OK) != 0) {
        runWait({ "mkdir", "-p", dir });
        if (FILE* f = fopen(path.c_str(), "w")) {
            fputs("# VapourSynth workers of the rlp_vapoursynth OpenFX plugin, all together.\n"
                  "# Set from Resolve with the effects' \"VapourSynth memory\" control.\n"
                  "[Slice]\nMemoryHigh=4G\nMemorySwapMax=0\nManagedOOMMemoryPressure=auto\n", f);
            fclose(f);
        }
        runWait({ "systemctl", "--user", "daemon-reload" });
    }
    ok = runWait({ "systemctl", "--user", "cat", "rlp-vs.slice" }) == 0; // fails without a user bus
    if (!ok) logf("no systemd user session: VapourSynth memory is not capped");
    else runWait({ "systemctl", "--user", "set-property", "rlp-vs.slice", "MemorySwapMax=0" }); // older slices
    return ok;
}

void setWorkerMemory(int gb)
{
    if (!workerSlice()) return;
    const int rc = runWait({ "systemctl", "--user", "set-property", "rlp-vs.slice",
                             "MemoryHigh=" + std::to_string(gb) + "G", "MemoryMax=infinity",
                             "MemorySwapMax=0",
                             "ManagedOOMMemoryPressure=auto" }); // the brake makes pressure: no oomd kill
    logf("VapourSynth memory cap set to %d GB (rc %d)", gb, rc);
}

pid_t spawnWorker(int fd, const std::vector<std::string>& extra)
{
    const std::string script = scriptPath();
    if (script.empty()) return -1;
    std::vector<std::string> env;
    for (char** e = environ; *e; ++e)
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16) && strncmp(*e, "LD_PRELOAD=", 11) &&
            strncmp(*e, "PYTHONHOME=", 11) && strncmp(*e, "PYTHONPATH=", 11))
            env.push_back(*e);
    std::vector<char*> envp;
    for (auto& s : env) envp.push_back(&s[0]);
    envp.push_back(nullptr);

    std::vector<std::string> args = { "python3", "-I", script };
    if (fd >= 0 && workerSlice())
        args.insert(args.begin(), { "systemd-run", "--user", "--scope", "--quiet", "--slice=rlp-vs.slice" });
    args.insert(args.end(), extra.begin(), extra.end());
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(&s[0]);
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, fd, 0);
        posix_spawn_file_actions_adddup2(&fa, fd, 1);
    }
    posix_spawn_file_actions_addopen(&fa, 2, logPath().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}

// --------------------------------------------------------------- worker

class Worker
{
public:
    ~Worker() { stop(); }

    bool running() const { return m_Fd >= 0; }

    bool start()
    {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return false;
        for (int fd : sv) { // frames are tens of MB: big buffers, fewer wake-ups
            const int sz = 8 << 20;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
        }
        m_Pid = spawnWorker(sv[1], {});
        close(sv[1]);
        if (m_Pid < 0) {
            close(sv[0]);
            return false;
        }
        m_Fd = sv[0];
        return true;
    }

    void stop()
    {
        if (m_Fd >= 0) close(m_Fd);
        m_Fd = -1;
        if (m_Pid > 0) {
            kill(m_Pid, SIGTERM);
            waitpid(m_Pid, nullptr, 0);
        }
        m_Pid = -1;
    }

    bool send(char tag, const void* data, uint64_t len)
    {
        char hdr[9];
        hdr[0] = tag;
        memcpy(hdr + 1, &len, 8);
        return writeAll(hdr, 9) && writeAll(data, len);
    }

    bool recv(char& tag, std::vector<char>& data)
    {
        char hdr[9];
        if (!readAll(hdr, 9)) return false;
        tag = hdr[0];
        uint64_t len;
        memcpy(&len, hdr + 1, 8);
        data.resize(len);
        return readAll(data.data(), len);
    }

private:
    bool writeAll(const void* p, uint64_t n)
    {
        const char* c = static_cast<const char*>(p);
        while (n) {
            // MSG_NOSIGNAL: a dead worker must not SIGPIPE Resolve.
            const ssize_t k = ::send(m_Fd, c, n, MSG_NOSIGNAL);
            if (k <= 0) return false;
            c += k;
            n -= k;
        }
        return true;
    }

    bool readAll(void* p, uint64_t n)
    {
        char* c = static_cast<char*>(p);
        while (n) {
            const ssize_t k = ::read(m_Fd, c, n);
            if (k <= 0) return false;
            c += k;
            n -= k;
        }
        return true;
    }

    pid_t m_Pid = -1;
    int m_Fd = -1;
};

// --------------------------------------------------------------- catalog

struct Arg
{
    std::string name, type, def; // type: int float bool str expr
    bool required;
};

struct Entry
{
    std::string id, label, group, hint;
    std::vector<Arg> args;
};

std::vector<Entry> g_Catalog;

std::vector<std::string> splitTabs(const std::string& line)
{
    std::vector<std::string> f;
    std::stringstream ss(line);
    std::string x;
    while (std::getline(ss, x, '\t')) f.push_back(x);
    return f;
}

void loadCatalog()
{
    const std::string path = runtimeDir() + "/catalog.tsv";
    if (access(path.c_str(), R_OK) != 0) {
        // First load: let the worker list the filters (a few seconds, once).
        const pid_t pid = spawnWorker(-1, { "--catalog", path });
        if (pid > 0) waitpid(pid, nullptr, 0);
    }
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const auto f = splitTabs(line);
        if (f.size() >= 4 && f[0] == "E")
            g_Catalog.push_back({ f[1], f[2], f[3], f.size() > 4 ? f[4] : "", {} });
        else if (f.size() >= 5 && f[0] == "A" && !g_Catalog.empty())
            g_Catalog.back().args.push_back({ f[1], f[2], f[3], f[4] == "1" });
    }
    logf("catalog: %zu filters from %s", g_Catalog.size(), path.c_str());
}

void addChoice(OFX::ImageEffectDescriptor& d, OFX::PageParamDescriptor* page, const char* name, const char* label,
               const char* hint, const std::vector<const char*>& opts, int def)
{
    OFX::ChoiceParamDescriptor* p = d.defineChoiceParam(name);
    p->setLabels(label, label, label);
    p->setHint(hint);
    for (const char* o : opts) p->appendOption(o);
    p->setDefault(def);
    p->setAnimates(false);
    page->addChild(*p);
}

static const int kLines[] = { 0, 480, 486, 576, 720, 1080 };

void addLines(OFX::ImageEffectDescriptor& d, OFX::PageParamDescriptor* page)
{
    addChoice(d, page, "lines", "Source lines",
              "The clip's own line count. When Resolve has scaled the clip to the timeline, the effect "
              "shrinks it back to these lines first, so Scaling can stay at Fit/Fill. Auto: 480 / 576 "
              "by frame rate for 4:3, 1080 for wider pictures",
              { "Auto", "480", "486", "576", "720", "1080" }, 0);
}

void addCommon(OFX::ImageEffectDescriptor& d, OFX::PageParamDescriptor* page)
{
    addChoice(d, page, "srcsize", "Source area",
              "Auto finds the picture by its alpha. For SD on an HD timeline set the clip's Input Scaling "
              "to \"Center crop with no resizing\" and its pixel aspect to Square so the effect gets the "
              "original lines",
              { "Auto", "720x576", "720x480", "720x486", "Whole frame" }, 0);
    OFX::IntParamDescriptor* m = d.defineIntParam("memgb");
    m->setLabels("VapourSynth memory (GB)", "VapourSynth memory (GB)", "VapourSynth memory (GB)");
    m->setHint("VapourSynth's memory for all these effects together (not Resolve): its frame cache shrinks to fit, and above it the system slows VapourSynth down instead of killing it");
    m->setDefault(4);
    m->setRange(1, 256);
    m->setDisplayRange(1, 32);
    m->setAnimates(false);
    page->addChild(*m);
    OFX::PushButtonParamDescriptor* b = d.definePushButtonParam("restart");
    b->setLabels("Restart VapourSynth", "Restart VapourSynth", "Restart VapourSynth");
    b->setHint("Drop cached frames, e.g. after changing the clip under the effect");
    page->addChild(*b);
}

void describeCommon(OFX::ImageEffectDescriptor& d, const std::string& label, const std::string& group,
                    const std::string& hint)
{
    d.setLabels(label, label, label);
    d.setPluginGrouping(group);
    d.setPluginDescription(hint);
    d.addSupportedContext(OFX::eContextFilter);
    d.addSupportedBitDepth(OFX::eBitDepthFloat);
    d.setSingleInstance(false);
    d.setHostFrameThreading(false);
    d.setSupportsMultiResolution(false);
    d.setSupportsTiles(false);
    d.setTemporalClipAccess(true);
    d.setRenderTwiceAlways(false);
    d.setSupportsMultipleClipPARs(false);
    d.setRenderThreadSafety(OFX::eRenderInstanceSafe);
    if (cuda().ok && !getenv("RLP_VS_NO_CUDA")) {
        d.setSupportsCudaRender(true);
        d.setSupportsCudaStream(true);
    }
}

OFX::PageParamDescriptor* describeClips(OFX::ImageEffectDescriptor& d)
{
    OFX::ClipDescriptor* src = d.defineClip(kOfxImageEffectSimpleSourceClipName);
    src->addSupportedComponent(OFX::ePixelComponentRGBA);
    src->setTemporalClipAccess(true);
    src->setSupportsTiles(false);
    OFX::ClipDescriptor* dst = d.defineClip(kOfxImageEffectOutputClipName);
    dst->addSupportedComponent(OFX::ePixelComponentRGBA);
    dst->setSupportsTiles(false);
    return d.definePageParam("Controls");
}

} // namespace

// --------------------------------------------------------------- effect base

class VSEffect : public OFX::ImageEffect
{
public:
    explicit VSEffect(OfxImageEffectHandle h) : ImageEffect(h)
    {
        m_Dst = fetchClip(kOfxImageEffectOutputClipName);
        m_Src = fetchClip(kOfxImageEffectSimpleSourceClipName);
        m_SrcSize = fetchChoiceParam("srcsize");
    }

    void render(const OFX::RenderArguments& args) override;
    void doRender(const OFX::RenderArguments& args);

    // Resolve hands out only the frames an effect declares (others come back
    // black), so ask for a window wide enough for temporal filters.
    void getFramesNeeded(const OFX::FramesNeededArguments& args, OFX::FramesNeededSetter& set) override
    {
        int step = 1;
        config(args.time, step);
        const OfxRangeD r = { args.time - kRadius * step, args.time + kRadius * step };
        set.setFramesNeeded(*m_Src, r);
    }
    static constexpr int kRadius = 16; // source frames each side; QTGMC Placebo needs ~10

    void changedParam(const OFX::InstanceChangedArgs& args, const std::string& name) override
    {
        if (name == "restart") {
            m_Worker.stop();
            m_Config.clear();
            m_Detected = -1;
        } else if (name == "memgb" && args.reason == OFX::eChangeUserEdit) {
            int gb;
            fetchIntParam("memgb")->getValue(gb);
            setWorkerMemory(gb);
        }
    }

protected:
    // The mode-specific JSON fields (without braces) for this frame, and the
    // number of timeline frames per source frame (2 for double-rate QTGMC).
    virtual std::string config(double time, int& step) = 0;

    OFX::Clip* m_Dst;
    OFX::Clip* m_Src;
    // Resolve's Fusion page renders field "none" and one call per clip frame;
    // the Edit page renders field "both" at the timeline's rate.
    bool m_ClipRate = false;
    // Fusion: 1 if the input shows each picture twice (a comp at twice the
    // clip's rate, where double-rate QTGMC fits), 0 if not, -1 not known yet.
    int m_Pairs = -1;

    bool samePicture(double a, double b)
    {
        std::unique_ptr<OFX::Image> x(m_Src->fetchImage(a)), y(m_Src->fetchImage(b));
        if (!x || !y) return false;
        const OfxRectI bx = x->getBounds(), by = y->getBounds();
        if (bx.x2 - bx.x1 != by.x2 - by.x1 || bx.y2 - bx.y1 != by.y2 - by.y1) return false;
        const int w = bx.x2 - bx.x1, h = bx.y2 - bx.y1;
        std::vector<float> px, py;
        if (!readImage(x.get(), px) || !readImage(y.get(), py)) return false;
        return memcmp(px.data(), py.data(), size_t(w) * h * 4 * sizeof(float)) == 0;
    }

    // Host memory or CUDA device memory, whichever the host gave this render.
    bool m_Gpu = false;
    void* m_Stream = nullptr;
    Pinned m_InPin, m_OutPin;
    // CUDA: the Auto source area, measured once per frame size (it means
    // reading the whole frame back from the GPU).
    std::tuple<int, int, int> m_RectKey { -1, -1, -1 };

    // A whole RGBA image as packed rows (OFX order, bottom-up) in host memory.
    bool readImage(OFX::Image* img, std::vector<float>& out)
    {
        const OfxRectI b = img->getBounds();
        const int w = b.x2 - b.x1, h = b.y2 - b.y1;
        out.resize(size_t(w) * h * 4);
        const size_t rb = size_t(w) * 4 * sizeof(float);
        if (m_Gpu)
            return cuda().copy(out.data(), rb, false, img->getPixelAddress(b.x1, b.y1), img->getRowBytes(), true, rb,
                               h, m_Stream) &&
                   cuda().sync(m_Stream);
        for (int y = 0; y < h; ++y) {
            const void* p = img->getPixelAddress(b.x1, b.y1 + y);
            if (!p) return false;
            memcpy(&out[size_t(y) * w * 4], p, rb);
        }
        return true;
    }

    int m_Detected = -1; // detectPairs' answer, once it has one

    // Pairs only if a frame repeats and the next one does not, so a still
    // scene proves nothing (-1: ask again later).
    int detectPairs(double t, double t0)
    {
        const double a = t - std::fmod(t - t0, 2.0);
        if (!samePicture(a, a + 1)) return 0;
        return samePicture(a + 1, a + 2) ? -1 : 1;
    }

private:
    struct Rect { int x, y, w, h; }; // OFX coordinates (y up), relative to image bounds
    Rect m_Rect {};                  // with m_RectKey

    Rect sourceRect(OFX::Image* src, int W, int H, int mode);
    bool exchange(const std::string& cfg, int64_t n, const Rect& r, double t0, int step,
                  std::vector<char>& out, std::string& err);
    void sendFrame(int64_t k, const Rect& r, double t0, int step);

    OFX::ChoiceParam* m_SrcSize;
    int64_t m_Rows = 0; // rows per frame the worker asked for (its last 'L')
    double m_FetchMs = 0; // trace timing of host frame fetches per render
    int m_Fetches = 0;
    Worker m_Worker;
    std::string m_Config;
};

VSEffect::Rect VSEffect::sourceRect(OFX::Image* src, int W, int H, int mode)
{
    static const int sizes[][2] = { { 0, 0 }, { 720, 576 }, { 720, 480 }, { 720, 486 } };
    if (mode >= 1 && mode <= 3) {
        const int w = std::min(sizes[mode][0], W), h = std::min(sizes[mode][1], H);
        return { (W - w) / 2, (H - h) / 2, w, h };
    }
    if (mode == 0 && src) {
        // Auto: the picture of an unscaled clip is opaque, Resolve's padding
        // around it is not.
        const OfxRectI b = src->getBounds();
        const int bw = b.x2 - b.x1;
        std::vector<float> pix;
        if (!readImage(src, pix)) return { 0, 0, W & ~1, H & ~1 };
        int x1 = W, x2 = -1, y1 = H, y2 = -1;
        for (int y = 0; y < std::min(H, b.y2 - b.y1); ++y) {
            const float* p = &pix[size_t(y) * bw * 4];
            for (int x = 0; x < W; ++x)
                if (p[4 * x + 3] > 0.001f) {
                    x1 = std::min(x1, x);
                    x2 = std::max(x2, x);
                    y1 = std::min(y1, y);
                    y2 = std::max(y2, y);
                }
        }
        if (x2 >= x1 && y2 >= y1) {
            // Keep the field parity: even height, counted from the top row.
            const int w = (x2 - x1 + 1) & ~1, h = (y2 - y1 + 1) & ~1;
            return { x1, y2 + 1 - h, w, h };
        }
    }
    return { 0, 0, W & ~1, H & ~1 };
}

void VSEffect::sendFrame(int64_t k, const Rect& r, double t0, int step)
{
    const auto f0 = std::chrono::steady_clock::now();
    std::unique_ptr<OFX::Image> img(m_Src->fetchImage(t0 + double(k) * step));
    m_FetchMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f0).count();
    ++m_Fetches;
    if (!img) {
        m_Worker.send('F', nullptr, 0);
        return;
    }
    const OfxRectI b = img->getBounds();
    // Only the native rows when Resolve enlarged the picture: point sampling at
    // each output row's centre, computed like zimg's Point so the same rows come out.
    const int rows = m_Rows > 0 && m_Rows < r.h ? int(m_Rows) : r.h;
    const size_t plane = size_t(r.w) * rows;
    std::vector<float> buf(3 * plane);
    auto rowAddr = [&](int row) {
        const int srow = rows == r.h ? row : int(std::floor((row + 0.5) / (double(rows) / r.h)));
        // Worker rows run top-down, OFX rows bottom-up.
        return img->getPixelAddress(b.x1 + r.x, b.y1 + r.y + r.h - 1 - srow);
    };
    float* staged = nullptr; // CUDA: the rows wanted, brought over first
    if (m_Gpu && (staged = m_InPin.get(size_t(r.w) * 4 * rows))) {
        const size_t rb = size_t(r.w) * 4 * sizeof(float);
        bool ok = true;
        for (int row = 0; row < rows && ok; ++row) {
            const void* a = rowAddr(row);
            ok = a && cuda().copy(staged + size_t(row) * r.w * 4, rb, false, a, rb, true, rb, 1, m_Stream);
        }
        if (!ok || !cuda().sync(m_Stream)) memset(staged, 0, size_t(r.w) * 4 * rows * sizeof(float));
    }
    if (m_Gpu && !staged) {
        m_Worker.send('F', nullptr, 0);
        return;
    }
    for (int row = 0; row < rows; ++row) {
        const float* p = m_Gpu ? staged + size_t(row) * r.w * 4 : static_cast<const float*>(rowAddr(row));
        if (!p) continue;
        for (int x = 0; x < r.w; ++x)
            for (int c = 0; c < 3; ++c) buf[c * plane + size_t(row) * r.w + x] = p[4 * x + c];
    }
    m_Worker.send('F', buf.data(), buf.size() * sizeof(float));
}

bool VSEffect::exchange(const std::string& cfg, int64_t n, const Rect& r, double t0, int step,
                        std::vector<char>& out, std::string& err)
{
    if (!m_Worker.running()) {
        m_Config.clear();
        if (!m_Worker.start()) {
            err = "cannot start python3 (VapourSynth worker)";
            return false;
        }
    }
    // Serve frame requests until the worker answers `want`.
    auto pump = [&](char want) {
        char tag;
        while (m_Worker.recv(tag, out)) {
            if (tag == 'N') {
                int64_t k;
                memcpy(&k, out.data(), 8);
                sendFrame(k, r, t0, step);
            } else if (tag == 'L') { // native rows the worker wants, 0 for all
                memcpy(&m_Rows, out.data(), 8);
            } else if (tag == want) {
                return true;
            } else if (tag == 'E') {
                err.assign(out.begin(), out.end());
                return false;
            }
        }
        err = "VapourSynth worker exited (see ~/.cache/rlp-vsofx.log)";
        m_Worker.stop();
        return false;
    };
    if (cfg != m_Config) {
        m_Config.clear();
        if (!m_Worker.send('C', cfg.data(), cfg.size()) || !pump('K')) return false;
        m_Config = cfg;
    }
    return m_Worker.send('R', &n, 8) && pump('O');
}

void VSEffect::render(const OFX::RenderArguments& args)
{
    try {
        doRender(args);
    } catch (const std::exception& e) {
        logf("render t=%g failed: %s", args.time, e.what());
        throw;
    } catch (...) {
        logf("render t=%g failed: unknown exception", args.time);
        throw;
    }
}

void VSEffect::doRender(const OFX::RenderArguments& args)
{
    const bool trace = access((logPath() + ".trace").c_str(), F_OK) == 0;
    const auto r0 = std::chrono::steady_clock::now();
    auto ms = [&r0] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count(); };
    m_ClipRate = args.fieldToRender == OFX::eFieldNone;
    m_Gpu = args.isEnabledCudaRender && cuda().ok && cuda().bind();
    m_Stream = m_Gpu ? args.pCudaStream : nullptr;
    std::unique_ptr<OFX::Image> dst(m_Dst->fetchImage(args.time));
    if (trace)
        logf("render t=%g host=%s scale=%g,%g depth=%d comps=%d field=%d", args.time, OFX::getImageEffectHostDescription()->hostName.c_str(), args.renderScale.x,
             args.renderScale.y, dst ? int(dst->getPixelDepth()) : -1, dst ? int(dst->getPixelComponents()) : -1,
             int(args.fieldToRender));
    if (!dst || dst->getPixelDepth() != OFX::eBitDepthFloat || dst->getPixelComponents() != OFX::ePixelComponentRGBA) {
        logf("render: unsupported output image, passing through");
        OFX::throwSuiteStatusException(kOfxStatErrUnsupported);
    }
    const OfxRectI db = dst->getBounds();
    const int W = db.x2 - db.x1, H = db.y2 - db.y1;

    int srcsize;
    m_SrcSize->getValueAtTime(args.time, srcsize);
    std::unique_ptr<OFX::Image> cur(m_Src->fetchImage(args.time));
    int SW = W, SH = H; // the source can be smaller than the output (NNEDI3 in Fusion)
    if (cur) {
        const OfxRectI sb = cur->getBounds();
        SW = std::min(W, sb.x2 - sb.x1);
        SH = std::min(H, sb.y2 - sb.y1);
    }
    // shortcut: on CUDA a clip whose position animates keeps the first Auto area; measure per frame if that matters.
    const auto key = std::make_tuple(SW, SH, srcsize);
    const bool cached = m_Gpu && key == m_RectKey;
    const Rect r = cached ? m_Rect : sourceRect(cur.get(), SW, SH, srcsize);
    if (m_Gpu && !cached) {
        m_RectKey = key;
        m_Rect = r;
    }
    cur.reset();
    if (trace) logf("  rect %d,%d %dx%d of %dx%d", r.x, r.y, r.w, r.h, W, H);

    // Fusion leaves some clip properties out; fall back to the effect's own.
    OfxRangeD range;
    try {
        range = m_Src->getFrameRange();
    } catch (...) {
        range = { 0.0, std::max(1.0, getEffectDuration()) - 1.0 };
    }
    double clipFps;
    try {
        clipFps = m_Src->getFrameRate();
    } catch (...) {
        try {
            clipFps = getFrameRate();
        } catch (...) {
            clipFps = 25.0;
        }
    }
    const double t0 = range.min;
    // The Edit page takes the Rate as set: its even frames are the source's own
    // whatever the clip's Retime, while frame blending or optical flow fills
    // the odd ones, so repeats cannot be looked for there. A clip's Fusion
    // comp runs at the clip's rate unless the input shows each picture twice.
    if (m_ClipRate && m_Detected < 0) m_Detected = detectPairs(args.time, t0);
    m_Pairs = m_ClipRate ? m_Detected : 1;
    int step = 1;
    const std::string mode = config(args.time, step);
    const int64_t total = int64_t(range.max - range.min) + 1;
    const int64_t frames = std::max<int64_t>(1, (total + step - 1) / step);
    const int64_t n = int64_t(std::llround(args.time - t0));
    const double fps = clipFps / step;

    char common[400];
    snprintf(common, sizeof common,
             "\"src_w\":%d,\"src_h\":%d,\"out_w\":%d,\"out_h\":%d,\"rect_x\":%d,\"rect_y\":%d,"
             "\"frames\":%lld,\"fps_num\":%d,\"fps_den\":1001,\"mem_gb\":%d,",
             r.w, r.h, W, H, r.x, H - (r.y + r.h), (long long)frames, int(std::lround(fps * 1001)),
             fetchIntParam("memgb")->getValue());
    const std::string cfg = "{" + std::string(common) + mode + "}";

    if (trace) logf("  range [%g,%g] fps %g cfg %s", range.min, range.max, fps, cfg.c_str());
    std::vector<char> out;
    std::string err;
    if (trace) logf("  timing: %.0f ms before exchange", ms());
    const auto x0 = std::chrono::steady_clock::now();
    m_FetchMs = 0;
    m_Fetches = 0;
    bool ok = exchange(cfg, n, r, t0, step, out, err);
    if (trace)
        logf("  timing: exchange %.0f ms, %d host fetches %.0f ms",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - x0).count(), m_Fetches, m_FetchMs);
    if (!ok && err.empty()) { // the worker died (crash, killed): one fresh try
        m_Worker.stop();
        m_Config.clear();
        ok = exchange(cfg, n, r, t0, step, out, err);
    }
    const size_t plane = size_t(W) * H;
    if (!ok && err.empty()) { // a send failed: the worker died under us
        err = "lost the VapourSynth worker; it restarts on the next frame";
        m_Worker.stop();
        m_Config.clear();
    }
    if (ok && out.size() != 3 * plane * sizeof(float)) err = "VapourSynth returned a frame of the wrong size";
    if (!err.empty()) out.clear(); // never read a partial buffer below
    if (trace) logf("  exchange ok=%d bytes=%zu err=%s", ok, out.size(), err.c_str());
    // Hosts that lack the message suite throw here; showing the error is
    // best effort, the frame must still be written.
    try {
        if (!err.empty()) {
            logf("error: %s", err.c_str());
            setPersistentMessage(OFX::Message::eMessageError, "", err);
        } else {
            clearPersistentMessage();
        }
    } catch (...) {
    }
    const float* o = reinterpret_cast<const float*>(out.data());
    float* staged = m_Gpu ? m_OutPin.get(size_t(W) * H * 4) : nullptr; // CUDA: built here, sent up in one copy
    if (m_Gpu && !staged) OFX::throwSuiteStatusException(kOfxStatErrMemory);
    auto rows = [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            float* d = m_Gpu ? staged + size_t(y) * W * 4 : static_cast<float*>(dst->getPixelAddress(db.x1, db.y1 + y));
            const size_t row = size_t(H - 1 - y) * W;
            for (int x = 0; x < W; ++x) {
                for (int c = 0; c < 3; ++c) d[4 * x + c] = out.empty() ? 0.f : o[c * plane + row + x];
                d[4 * x + 3] = 1.f;
            }
        }
    };
    { // planar to RGBA on a few threads: one alone takes ~10 ms at 2560x1920
        const int n = 8;
        std::vector<std::thread> pool;
        for (int i = 1; i < n; ++i) pool.emplace_back(rows, H * i / n, H * (i + 1) / n);
        rows(0, H / n);
        for (auto& t : pool) t.join();
    }
    if (m_Gpu) {
        const size_t rb = size_t(W) * 4 * sizeof(float);
        if (!cuda().copy(dst->getPixelAddress(db.x1, db.y1), dst->getRowBytes(), true, staged, rb, false, rb, H,
                         m_Stream) ||
            !cuda().sync(m_Stream))
            logf("render t=%g: CUDA copy to the output failed", args.time);
    }
    if (trace) logf("  timing: render total %.0f ms (%s)", ms(), m_Gpu ? "cuda" : "cpu");
}

// --------------------------------------------------------------- QTGMC

class QTGMCEffect : public VSEffect
{
public:
    explicit QTGMCEffect(OfxImageEffectHandle h) : VSEffect(h)
    {
        m_Rate = fetchChoiceParam("rate");
        m_Preset = fetchChoiceParam("preset");
        m_Field = fetchChoiceParam("fieldorder");
        m_Lines = fetchChoiceParam("lines");
        m_NNEDI3 = fetchBooleanParam("nnedi3");
        m_NNQuality = fetchChoiceParam("nnquality");
        m_NNFactor = fetchChoiceParam("nnfactor");
        showNNEDI3();
    }

    void changedParam(const OFX::InstanceChangedArgs& args, const std::string& name) override
    {
        VSEffect::changedParam(args, name);
        if (name == "nnedi3") showNNEDI3();
    }

protected:
    std::string config(double t, int& step) override
    {
        int rate, preset, field, nnq, nnf;
        bool nn;
        m_Rate->getValueAtTime(t, rate);
        m_Preset->getValueAtTime(t, preset);
        m_Field->getValueAtTime(t, field);
        bool tff = field != 2;
        if (field == 0) { // Auto: what the host reports for the clip; TFF if it does not say
            try {
                tff = m_Src->getFieldOrder() != OFX::eFieldLower;
            } catch (...) { // Fusion has no field order property
                tff = true;
            }
        }
        // A clip's Fusion comp runs once per clip frame: same rate only. A
        // Fusion Composition at twice the clip's rate shows each picture
        // twice, like the Edit page, and takes double rate.
        if (rate == 0 && m_Pairs == 0) rate = 1; // Fusion comp at the clip's own rate
        // Double rate needs a timeline at twice the clip's rate; Resolve then
        // shows each source frame twice, so source frame k sits at t0 + 2k.
        step = rate == 0 ? 2 : 1;
        char b[200];
        int lines;
        m_Lines->getValueAtTime(t, lines);
        m_NNEDI3->getValueAtTime(t, nn);
        m_NNQuality->getValueAtTime(t, nnq);
        m_NNFactor->getValueAtTime(t, nnf);
        snprintf(b, sizeof b,
                 "\"mode\":\"qtgmc\",\"rate\":\"%s\",\"preset\":%d,\"tff\":%s,\"lines\":%d,"
                 "\"nnedi3\":%s,\"quality\":%d,\"nnfactor\":%d",
                 rate == 0 ? "double" : "single", preset, tff ? "true" : "false", kLines[lines],
                 nn ? "true" : "false", nnq, nnf == 0 ? 0 : 1 << nnf);
        return b;
    }

private:
    // The NNEDI3 settings only apply with the box ticked.
    void showNNEDI3()
    {
        const bool on = m_NNEDI3->getValue();
        m_NNQuality->setEnabled(on);
        m_NNFactor->setEnabled(on);
    }

    OFX::ChoiceParam* m_Rate;
    OFX::BooleanParam* m_NNEDI3;
    OFX::ChoiceParam* m_NNQuality;
    OFX::ChoiceParam* m_NNFactor;
    OFX::ChoiceParam* m_Lines;
    OFX::ChoiceParam* m_Preset;
    OFX::ChoiceParam* m_Field;
};

class QTGMCFactory : public OFX::PluginFactoryHelper<QTGMCFactory>
{
public:
    QTGMCFactory() : OFX::PluginFactoryHelper<QTGMCFactory>(kIdPrefix "qtgmc", 1, 0) {}

    void describe(OFX::ImageEffectDescriptor& d) override
    {
        describeCommon(d, "QTGMC Deinterlace", kGrouping, "QTGMC deinterlacing via VapourSynth");
    }

    void describeInContext(OFX::ImageEffectDescriptor& d, OFX::ContextEnum) override
    {
        OFX::PageParamDescriptor* page = describeClips(d);
        addChoice(d, page, "rate", "Output rate",
                  "Double rate (60p from 60i) needs a timeline at twice the clip's frame rate; the clip's "
                  "Retime setting does not matter",
                  { "Double rate", "Same rate" }, 0);
        addChoice(d, page, "preset", "Preset", "QTGMC preset: slower is better",
                  std::vector<const char*>(std::begin(kPresets), std::end(kPresets)), 2);
        addChoice(d, page, "fieldorder", "Field dominance",
                  "Automatic uses the field order Resolve reports for the clip (Clip Attributes)",
                  { "Automatic", "Top field first", "Bottom field first" }, 0);
        OFX::BooleanParamDescriptor* nn = d.defineBooleanParam("nnedi3");
        nn->setLabels("Upscale with NNEDI3", "Upscale with NNEDI3", "Upscale with NNEDI3");
        nn->setHint("Enlarge the deinterlaced picture to the timeline size with NNEDI3 instead of Spline36 "
                    "(when Resolve has scaled the clip up)");
        nn->setDefault(false);
        nn->setAnimates(false);
        page->addChild(*nn);
        addChoice(d, page, "nnfactor", "NNEDI3 size",
                  "Timeline resolution fills the timeline frame; 2x / 4x enlarge the source's own size "
                  "and sit centred (shrunk to fit if larger)",
                  { "Timeline resolution", "2x", "4x" }, 0);
        addChoice(d, page, "nnquality", "NNEDI3 quality", "Higher is sharper and slower",
                  { "Fast", "Normal", "High", "Maximum" }, 2);
        addLines(d, page);
        addCommon(d, page);
    }

    OFX::ImageEffect* createInstance(OfxImageEffectHandle h, OFX::ContextEnum) override { return new QTGMCEffect(h); }
};

// --------------------------------------------------------------- NNEDI3

class NNEDI3Effect : public VSEffect
{
public:
    explicit NNEDI3Effect(OfxImageEffectHandle h) : VSEffect(h)
    {
        m_Factor = fetchChoiceParam("factor");
        m_Aspect = fetchChoiceParam("aspect");
        m_Quality = fetchChoiceParam("quality");
        m_Lines = fetchChoiceParam("lines");
    }

protected:
    std::string config(double t, int&) override
    {
        static const char* const aspects[] = { "square", "4:3", "16:9" };
        static const char* const factors[] = { "1.5", "2", "3", "4" };
        int factor, aspect, quality, lines;
        m_Factor->getValueAtTime(t, factor);
        m_Aspect->getValueAtTime(t, aspect);
        m_Quality->getValueAtTime(t, quality);
        m_Lines->getValueAtTime(t, lines);
        char b[192];
        snprintf(b, sizeof b, "\"mode\":\"nnedi3\",\"factor\":%s,\"aspect\":\"%s\",\"quality\":%d,\"lines\":%d",
                 factors[factor], aspects[aspect], quality, kLines[lines]);
        return b;
    }

private:
    OFX::ChoiceParam* m_Factor;
    OFX::ChoiceParam* m_Aspect;
    OFX::ChoiceParam* m_Quality;
    OFX::ChoiceParam* m_Lines;
};

class NNEDI3Factory : public OFX::PluginFactoryHelper<NNEDI3Factory>
{
public:
    NNEDI3Factory() : OFX::PluginFactoryHelper<NNEDI3Factory>(kIdPrefix "nnedi3", 1, 0) {}

    void describe(OFX::ImageEffectDescriptor& d) override
    {
        describeCommon(d, "NNEDI3 Upscale", kGrouping, "NNEDI3 upscaling up to 4x via VapourSynth");
    }

    void describeInContext(OFX::ImageEffectDescriptor& d, OFX::ContextEnum) override
    {
        OFX::PageParamDescriptor* page = describeClips(d);
        addChoice(d, page, "factor", "Scale",
                  "Enlarge the source; if that does not fit the timeline it is shrunk to fit. A clip that "
                  "Resolve already scaled to the timeline is redone with NNEDI3 at the size it has there",
                  { "1.5x", "2x", "3x", "4x" }, 1);
        addChoice(d, page, "aspect", "Display aspect",
                  "Square keeps the pixel grid; 4:3 / 16:9 resize the width for SD sources",
                  { "Square pixels", "4:3", "16:9" }, 0);
        addChoice(d, page, "quality", "Quality", "Higher is sharper and slower",
                  { "Fast", "Normal", "High", "Maximum" }, 2);
        addLines(d, page);
        addCommon(d, page);
    }

    OFX::ImageEffect* createInstance(OfxImageEffectHandle h, OFX::ContextEnum) override { return new NNEDI3Effect(h); }
};

// --------------------------------------------------------------- Y/C delay

class YCDelayEffect : public VSEffect
{
public:
    explicit YCDelayEffect(OfxImageEffectHandle h) : VSEffect(h)
    {
        m_Dx = fetchDoubleParam("dx");
        m_Dy = fetchDoubleParam("dy");
    }

protected:
    std::string config(double t, int&) override
    {
        double dx, dy;
        m_Dx->getValueAtTime(t, dx);
        m_Dy->getValueAtTime(t, dy);
        char b[96];
        snprintf(b, sizeof b, "\"mode\":\"ycdelay\",\"dx\":%.4f,\"dy\":%.4f", dx, dy);
        return b;
    }

private:
    OFX::DoubleParam* m_Dx;
    OFX::DoubleParam* m_Dy;
};

class YCDelayFactory : public OFX::PluginFactoryHelper<YCDelayFactory>
{
public:
    YCDelayFactory() : OFX::PluginFactoryHelper<YCDelayFactory>(kIdPrefix "ycdelay", 1, 0) {}

    void describe(OFX::ImageEffectDescriptor& d) override
    {
        describeCommon(d, "Y/C Delay", kGrouping, "Shift the chroma against the luma (tape Y/C delay)");
    }

    void describeInContext(OFX::ImageEffectDescriptor& d, OFX::ContextEnum) override
    {
        OFX::PageParamDescriptor* page = describeClips(d);
        for (auto [name, label, hint] : { std::tuple{ "dx", "Horizontal (px)", "Positive moves the colour right" },
                                          std::tuple{ "dy", "Vertical (px)", "Positive moves the colour down" } }) {
            OFX::DoubleParamDescriptor* q = d.defineDoubleParam(name);
            q->setLabels(label, label, label);
            q->setHint(hint);
            q->setDefault(0);
            q->setRange(-50, 50);
            q->setDisplayRange(-10, 10);
            q->setIncrement(0.25);
            q->setDigits(2);
            page->addChild(*q);
        }
        addCommon(d, page);
    }

    OFX::ImageEffect* createInstance(OfxImageEffectHandle h, OFX::ContextEnum) override { return new YCDelayEffect(h); }
};

// --------------------------------------------------------------- catalog filters

class FilterEffect : public VSEffect
{
public:
    FilterEffect(OfxImageEffectHandle h, const Entry& e) : VSEffect(h), m_Entry(e)
    {
        m_Format = fetchChoiceParam("format");
        m_Touched = fetchStringParam("n__set");
    }

    // C plugins do not report their defaults, so an optional slider is passed
    // only after the user has moved it; the set is saved with the effect.
    void changedParam(const OFX::InstanceChangedArgs& args, const std::string& name) override
    {
        VSEffect::changedParam(args, name);
        if (name.rfind("n_", 0) != 0 || name == "n__set" || args.reason != OFX::eChangeUserEdit) return;
        std::string set;
        m_Touched->getValue(set);
        if (("," + set + ",").find("," + name + ",") == std::string::npos)
            m_Touched->setValue(set.empty() ? name : set + "," + name);
    }

protected:
    std::string config(double t, int&) override
    {
        int fmt;
        m_Format->getValueAtTime(t, fmt);
        std::string touched;
        m_Touched->getValue(touched);
        touched = "," + touched + ",";
        std::string args;
        for (const Arg& a : m_Entry.args) {
            std::string v, type = a.type;
            if (type[0] == 'o') { // optional slider: only once moved
                const std::string pn = "n_" + a.name;
                if (touched.find("," + pn + ",") == std::string::npos) continue;
                type = type.substr(1);
                if (type == "int") {
                    int x;
                    fetchIntParam(pn)->getValueAtTime(t, x);
                    v = std::to_string(x);
                } else {
                    double x;
                    fetchDoubleParam(pn)->getValueAtTime(t, x);
                    char b[40];
                    snprintf(b, sizeof b, "%.17g", x);
                    v = b;
                }
                if (!args.empty()) args += ',';
                args += jsonStr(a.name) + ":[" + jsonStr(type) + "," + v + "]";
                continue;
            }
            const std::string pn = "a_" + a.name;
            if (a.type == "int") {
                int x;
                fetchIntParam(pn)->getValueAtTime(t, x);
                v = std::to_string(x);
            } else if (a.type == "float") {
                double x;
                fetchDoubleParam(pn)->getValueAtTime(t, x);
                char b[40];
                snprintf(b, sizeof b, "%.17g", x);
                v = b;
            } else if (a.type == "bool") {
                bool x;
                fetchBooleanParam(pn)->getValueAtTime(t, x);
                v = x ? "true" : "false";
            } else {
                std::string x;
                fetchStringParam(pn)->getValueAtTime(t, x);
                v = jsonStr(x);
            }
            if (!args.empty()) args += ',';
            args += jsonStr(a.name) + ":[" + jsonStr(a.type) + "," + v + "]";
        }
        return "\"mode\":\"filter\",\"filter\":" + jsonStr(m_Entry.id) + ",\"format\":\"" + kFormats[fmt] +
               "\",\"args\":{" + args + "}";
    }

private:
    const Entry& m_Entry;
    OFX::ChoiceParam* m_Format;
    OFX::StringParam* m_Touched;
};

void describeFilter(OFX::ImageEffectDescriptor& d, const Entry& e)
{
    OFX::PageParamDescriptor* page = describeClips(d);
    for (const Arg& a : e.args) {
        const std::string pn = "a_" + a.name;
        const std::string hint = a.type == "expr"
                                     ? std::string(a.required ? "Required. " : "") +
                                           "Python value (number, list, 'text'); empty uses the filter's default"
                                     : "";
        OFX::ParamDescriptor* p;
        if (a.type == "oint" || a.type == "ofloat") { // "n_": a new name, as the type changed from text
            const std::string nn = "n_" + a.name;
            const char* h = "The filter's own default until you move it";
            if (a.type == "oint") {
                OFX::IntParamDescriptor* q = d.defineIntParam(nn);
                q->setDefault(0);
                q->setRange(INT_MIN, INT_MAX);
                q->setDisplayRange(0, 100);
                p = q;
            } else {
                OFX::DoubleParamDescriptor* q = d.defineDoubleParam(nn);
                q->setDefault(0);
                q->setRange(-1e9, 1e9);
                q->setDisplayRange(0, 10);
                p = q;
            }
            p->setLabels(a.name, a.name, a.name);
            p->setHint(h);
            page->addChild(*p);
            continue;
        }
        if (a.type == "int") {
            OFX::IntParamDescriptor* q = d.defineIntParam(pn);
            const int def = atoi(a.def.c_str());
            q->setDefault(def);
            q->setRange(INT_MIN, INT_MAX);
            q->setDisplayRange(std::min(0, def * 2), std::max(10, def * 4));
            p = q;
        } else if (a.type == "float") {
            OFX::DoubleParamDescriptor* q = d.defineDoubleParam(pn);
            const double def = atof(a.def.c_str());
            q->setDefault(def);
            q->setRange(-1e9, 1e9);
            q->setDisplayRange(std::min(0.0, def * 2), std::max(1.0, def * 4));
            p = q;
        } else if (a.type == "bool") {
            OFX::BooleanParamDescriptor* q = d.defineBooleanParam(pn);
            q->setDefault(a.def == "1");
            p = q;
        } else {
            OFX::StringParamDescriptor* q = d.defineStringParam(pn);
            q->setDefault(a.def);
            q->setStringType(OFX::eStringTypeSingleLine);
            p = q;
        }
        p->setLabels(a.name, a.name, a.name);
        p->setHint(hint);
        page->addChild(*p);
    }
    OFX::StringParamDescriptor* touched = d.defineStringParam("n__set");
    touched->setIsSecret(true);
    touched->setDefault("");
    page->addChild(*touched);
    addChoice(d, page, "format", "Process as",
              "Pixel format handed to the filter; if it refuses, float and 8-bit are tried next",
              std::vector<const char*>(std::begin(kFormats), std::end(kFormats)), 0);
    addCommon(d, page);
}

// One factory class per catalog slot: the OFX support library gives each
// factory class its own entry point, so hundreds of effects need hundreds of
// classes.
constexpr size_t kMaxFilters = 1024;

template <size_t I>
class FilterFactory : public OFX::PluginFactoryHelper<FilterFactory<I>>
{
public:
    FilterFactory() : OFX::PluginFactoryHelper<FilterFactory<I>>(kIdPrefix "vs." + g_Catalog[I].id, 1, 0) {}

    void describe(OFX::ImageEffectDescriptor& d) override
    {
        const Entry& e = g_Catalog[I];
        describeCommon(d, e.label, e.group, e.hint);
    }

    void describeInContext(OFX::ImageEffectDescriptor& d, OFX::ContextEnum) override
    {
        describeFilter(d, g_Catalog[I]);
    }

    OFX::ImageEffect* createInstance(OfxImageEffectHandle h, OFX::ContextEnum) override
    {
        return new FilterEffect(h, g_Catalog[I]);
    }
};

template <size_t... Is>
void addFilterFactories(OFX::PluginFactoryArray& ids, std::index_sequence<Is...>)
{
    ((Is < g_Catalog.size() ? ids.push_back(new FilterFactory<Is>()) : void()), ...);
}

void OFX::Plugin::getPluginIDs(PluginFactoryArray& ids)
{
    static QTGMCFactory qtgmc;
    static NNEDI3Factory nnedi3;
    ids.push_back(&qtgmc);
    ids.push_back(&nnedi3);
    static YCDelayFactory ycdelay;
    ids.push_back(&ycdelay);
    static bool loaded = false;
    static PluginFactoryArray filters;
    if (!loaded) {
        loaded = true;
        loadCatalog();
        if (g_Catalog.size() > kMaxFilters) {
            logf("catalog: only the first %zu of %zu filters are offered", kMaxFilters, g_Catalog.size());
            g_Catalog.resize(kMaxFilters);
        }
        addFilterFactories(filters, std::make_index_sequence<kMaxFilters>());
    }
    ids.insert(ids.end(), filters.begin(), filters.end());
}
