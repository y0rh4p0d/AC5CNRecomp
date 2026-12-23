#include "ps2_iop_bridge.h"
#include "ps2_hdfmv.h"
#include "ps2_vfs.h"

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace
{
    constexpr uint32_t kSifRpcmNowait = 0x01u;
    constexpr size_t kAudioRingFrames = 16384u;
    constexpr size_t kAudioPrebufferFrames = 2048u; /* ~42ms initial jitter cushion */
    constexpr size_t kAudioHighWaterFrames = 6144u; /* ~128ms max backlog before trimming */
    constexpr size_t kAudioTrimTargetFrames = 3072u;

    struct OpenHostFile
    {
        const ps2_disc_file *vfsFile = nullptr;
        FILE *fp = nullptr;
        uint64_t size = 0;
        bool isDiscImage = false;
    };

    bool seekFile64(FILE *fp, uint64_t offset)
    {
#ifdef _WIN32
        return _fseeki64(fp, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
        return fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
    }

    int64_t fileSize64(FILE *fp)
    {
#ifdef _WIN32
        if (_fseeki64(fp, 0, SEEK_END) != 0) return -1;
        const int64_t sz = static_cast<int64_t>(_ftelli64(fp));
        _fseeki64(fp, 0, SEEK_SET);
        return sz;
#else
        if (fseeko(fp, 0, SEEK_END) != 0) return -1;
        const int64_t sz = static_cast<int64_t>(ftello(fp));
        fseeko(fp, 0, SEEK_SET);
        return sz;
#endif
    }

    std::string stripCdPrefix(std::string_view path)
    {
        auto startsWithCaseInsensitive = [](std::string_view s, std::string_view prefix) {
            if (s.size() < prefix.size())
                return false;
            for (size_t i = 0; i < prefix.size(); ++i)
            {
                char a = s[i];
                char b = prefix[i];
                if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
                if (a != b)
                    return false;
            }
            return true;
        };

        if (startsWithCaseInsensitive(path, "cdrom0:"))
            path.remove_prefix(7);
        else if (startsWithCaseInsensitive(path, "cdrom:"))
            path.remove_prefix(6);
        else if (startsWithCaseInsensitive(path, "host0:"))
            path.remove_prefix(6);
        else if (startsWithCaseInsensitive(path, "host:"))
            path.remove_prefix(5);

        return std::string(path);
    }

    class Ac5IopHost final : public ps2x::iop::IopHost
    {
    public:
        void setDiscPath(const char *discPath)
        {
            m_discPath = discPath ? discPath : "";
            m_discIsDir = false;
            if (!m_discPath.empty())
            {
#ifdef _WIN32
                /* Use ANSI Win32 API so non-UTF8 (e.g. GBK/CP936) Chinese paths
                   passed via Windows argv never throw std::filesystem_error. */
                const DWORD attr = GetFileAttributesA(m_discPath.c_str());
                m_discIsDir = (attr != INVALID_FILE_ATTRIBUTES) &&
                              ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
#else
                struct stat st{};
                m_discIsDir = (stat(m_discPath.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
#endif
            }
        }

        void resetHostState()
        {
            for (auto &[id, entry] : m_files)
            {
                if (entry.fp)
                    std::fclose(entry.fp);
            }
            m_files.clear();
            m_nextFileHandle = 1;
            m_nextIopHandle = 0x100u;

            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioRead = 0;
            m_audioWrite = 0;
            m_audioCount = 0;
            m_audioPrimed = false;
            m_audioEmptyRuns = 0;
            m_lastSampleL = 0;
            m_lastSampleR = 0;
            m_audioProducedFrames = 0;
            m_audioNonZeroFrames = 0;
            m_audioPeak = 0;
        }

        void audioStats(uint64_t &produced, uint64_t &nonzero, int32_t &peak)
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            produced = m_audioProducedFrames;
            nonzero = m_audioNonZeroFrames;
            peak = m_audioPeak;
        }

        void setActiveGuestContext(ps2_ctx *ctx) { m_activeCtx = ctx; }

        uint32_t mixAudio(int16_t *out, uint32_t frames)
        {
            if (!out || frames == 0u)
                return 0u;
            std::lock_guard<std::mutex> lock(m_audioMutex);
            if (!m_audioPrimed)
            {
                if (m_audioCount < kAudioPrebufferFrames)
                    return 0u;
                m_audioPrimed = true;
                m_audioEmptyRuns = 0;
            }
            if (m_audioCount == 0u)
            {
                if (++m_audioEmptyRuns >= 8u)
                    m_audioPrimed = false;
                /* Smoothly decay last sample to avoid audible click on a brief underrun. */
                for (uint32_t i = 0; i < frames && (m_lastSampleL || m_lastSampleR); ++i)
                {
                    m_lastSampleL = static_cast<int16_t>((m_lastSampleL * 15) / 16);
                    m_lastSampleR = static_cast<int16_t>((m_lastSampleR * 15) / 16);
                    const int32_t l = static_cast<int32_t>(out[i * 2u + 0u]) + m_lastSampleL;
                    const int32_t r = static_cast<int32_t>(out[i * 2u + 1u]) + m_lastSampleR;
                    out[i * 2u + 0u] = static_cast<int16_t>(std::clamp<int32_t>(l, -32768, 32767));
                    out[i * 2u + 1u] = static_cast<int16_t>(std::clamp<int32_t>(r, -32768, 32767));
                }
                return 0u;
            }
            m_audioEmptyRuns = 0;
            if (m_audioCount > kAudioHighWaterFrames)
            {
                const size_t drop = m_audioCount - kAudioTrimTargetFrames;
                m_audioRead = (m_audioRead + drop) % kAudioRingFrames;
                m_audioCount -= drop;
            }
            const uint32_t avail = static_cast<uint32_t>(std::min<size_t>(frames, m_audioCount));
            for (uint32_t i = 0; i < avail; ++i)
            {
                const size_t idx = (m_audioRead + i) % kAudioRingFrames;
                m_lastSampleL = m_audioRing[idx * 2u + 0u];
                m_lastSampleR = m_audioRing[idx * 2u + 1u];
                const int32_t l = static_cast<int32_t>(out[i * 2u + 0u]) + m_lastSampleL;
                const int32_t r = static_cast<int32_t>(out[i * 2u + 1u]) + m_lastSampleR;
                out[i * 2u + 0u] = static_cast<int16_t>(std::clamp<int32_t>(l, -32768, 32767));
                out[i * 2u + 1u] = static_cast<int16_t>(std::clamp<int32_t>(r, -32768, 32767));
            }
            m_audioRead = (m_audioRead + avail) % kAudioRingFrames;
            m_audioCount -= avail;
            for (uint32_t i = avail; i < frames && (m_lastSampleL || m_lastSampleR); ++i)
            {
                m_lastSampleL = static_cast<int16_t>((m_lastSampleL * 15) / 16);
                m_lastSampleR = static_cast<int16_t>((m_lastSampleR * 15) / 16);
                const int32_t l = static_cast<int32_t>(out[i * 2u + 0u]) + m_lastSampleL;
                const int32_t r = static_cast<int32_t>(out[i * 2u + 1u]) + m_lastSampleR;
                out[i * 2u + 0u] = static_cast<int16_t>(std::clamp<int32_t>(l, -32768, 32767));
                out[i * 2u + 1u] = static_cast<int16_t>(std::clamp<int32_t>(r, -32768, 32767));
            }
            return avail;
        }

        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            if (address >= PS2_SPR_BASE && address < PS2_SPR_BASE + PS2_SPR_SIZE)
            {
                normalized = address;
                return true;
            }
            const uint32_t phys = address & 0x1FFFFFFFu;
            if (phys < PS2_RAM_SIZE)
            {
                normalized = phys;
                return true;
            }
            return false;
        }

        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if (!destination || size == 0u)
                return true;
            uint32_t norm = 0;
            if (!normalizeGuestAddress(address, norm))
                return false;
            if (norm >= PS2_SPR_BASE)
            {
                const uint32_t off = norm - PS2_SPR_BASE;
                if (off + size > PS2_SPR_SIZE || !ps2_spr)
                    return false;
                std::memcpy(destination, ps2_spr + off, size);
                return true;
            }
            if (norm + size > PS2_RAM_SIZE || !ps2_ram)
                return false;
            std::memcpy(destination, ps2_ram + norm, size);
            return true;
        }

        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if (!source || size == 0u)
                return true;
            uint32_t norm = 0;
            if (!normalizeGuestAddress(address, norm))
                return false;
            if (norm >= PS2_SPR_BASE)
            {
                const uint32_t off = norm - PS2_SPR_BASE;
                if (off + size > PS2_SPR_SIZE || !ps2_spr)
                    return false;
                std::memcpy(ps2_spr + off, source, size);
                return true;
            }
            if (norm + size > PS2_RAM_SIZE || !ps2_ram)
                return false;
            std::memcpy(ps2_ram + norm, source, size);
            return true;
        }

        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (size == 0u)
                return true;
            uint32_t norm = 0;
            if (!normalizeGuestAddress(address, norm))
                return false;
            if (norm >= PS2_SPR_BASE)
            {
                const uint32_t off = norm - PS2_SPR_BASE;
                if (off + size > PS2_SPR_SIZE || !ps2_spr)
                    return false;
                std::memset(ps2_spr + off, 0, size);
                return true;
            }
            if (norm + size > PS2_RAM_SIZE || !ps2_ram)
                return false;
            std::memset(ps2_ram + norm, 0, size);
            return true;
        }

        uint32_t allocateIopHandle(ps2x::iop::IopHandleKind kind) override
        {
            (void)kind;
            return m_nextIopHandle++;
        }

        uint32_t allocateGuest(uint32_t size, uint32_t alignment) override
        {
            (void)size;
            (void)alignment;
            return 0u;
        }

        void freeGuest(uint32_t address) override
        {
            (void)address;
        }

        void audioCommand(uint32_t sid, uint32_t function,
                          ps2x::iop::GuestBuffer send,
                          ps2x::iop::GuestBuffer receive) override
        {
            (void)sid;
            (void)function;
            (void)send;
            (void)receive;
        }

        void audioOutput(const int16_t *samples, size_t frames) override
        {
            if (!samples || frames == 0u)
                return;
            std::lock_guard<std::mutex> lock(m_audioMutex);
            for (size_t i = 0; i < frames; ++i)
            {
                if (m_audioCount == kAudioRingFrames)
                {
                    m_audioRead = (m_audioRead + 1u) % kAudioRingFrames;
                    --m_audioCount;
                }
                const size_t idx = m_audioWrite;
                const int16_t sl = samples[i * 2u + 0u];
                const int16_t sr = samples[i * 2u + 1u];
                m_audioRing[idx * 2u + 0u] = sl;
                m_audioRing[idx * 2u + 1u] = sr;
                m_audioWrite = (m_audioWrite + 1u) % kAudioRingFrames;
                ++m_audioCount;
                ++m_audioProducedFrames;
                if (sl != 0 || sr != 0)
                {
                    ++m_audioNonZeroFrames;
                    const int32_t al = sl < 0 ? -static_cast<int32_t>(sl) : static_cast<int32_t>(sl);
                    const int32_t ar = sr < 0 ? -static_cast<int32_t>(sr) : static_cast<int32_t>(sr);
                    if (al > m_audioPeak) m_audioPeak = al;
                    if (ar > m_audioPeak) m_audioPeak = ar;
                }
            }
        }

        std::string hostPath(ps2x::iop::HostPathKind kind) const override
        {
            if (kind == ps2x::iop::HostPathKind::CdImage && !m_discIsDir)
                return m_discPath;
            if (kind == ps2x::iop::HostPathKind::CdRoot && m_discIsDir)
                return m_discPath;
            return {};
        }

        std::string translateGuestPath(std::string_view path) const override
        {
            return stripCdPrefix(path);
        }

        uint64_t openHostFile(std::string_view path) override
        {
            const std::string clean = stripCdPrefix(path);
            const bool isDiscImg = (!m_discPath.empty() && !m_discIsDir &&
                                    (path == m_discPath || clean == m_discPath));
            if (!isDiscImg && ps2_vfs_ready())
            {
                const ps2_disc_file *vf = ps2_vfs_find(clean.c_str());
                if (vf)
                {
                    ps2_hdfmv_on_cd_read(vf->lsn, 1u);
                    const uint64_t id = m_nextFileHandle++;
                    m_files.emplace(id, OpenHostFile{vf, nullptr, vf->size, false});
                    return id;
                }
            }

            FILE *fp = std::fopen(clean.c_str(), "rb");
            if (!fp && clean != path)
                fp = std::fopen(std::string(path).c_str(), "rb");
            if (!fp)
                return 0u;
            const int64_t sz = fileSize64(fp);
            if (sz < 0)
            {
                std::fclose(fp);
                return 0u;
            }
            const uint64_t id = m_nextFileHandle++;
            m_files.emplace(id, OpenHostFile{nullptr, fp, static_cast<uint64_t>(sz), isDiscImg});
            return id;
        }

        bool hostFileSize(uint64_t handle, uint64_t &size) const override
        {
            const auto it = m_files.find(handle);
            if (it == m_files.end())
                return false;
            size = it->second.size;
            return true;
        }

        bool readHostFile(uint64_t handle, uint64_t offset,
                          void *destination, size_t size,
                          size_t &bytesRead) override
        {
            bytesRead = 0u;
            const auto it = m_files.find(handle);
            if (it == m_files.end() || !destination)
                return false;
            if (offset >= it->second.size || size == 0u)
                return true;
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(size, it->second.size - offset));
            if (it->second.vfsFile)
            {
                const int got = ps2_vfs_read(it->second.vfsFile, offset,
                                             static_cast<u32>(want), destination);
                if (got < 0)
                    return false;
                bytesRead = static_cast<size_t>(got);
                return true;
            }
            if (!it->second.fp)
                return false;
            if (!seekFile64(it->second.fp, offset))
                return false;
            bytesRead = std::fread(destination, 1, want, it->second.fp);
            if (it->second.isDiscImage && bytesRead >= 2048u)
                ps2_hdfmv_on_cd_read(static_cast<u32>(offset / 2048u),
                                     static_cast<u32>(bytesRead / 2048u));
            return true;
        }

        void closeHostFile(uint64_t handle) override
        {
            const auto it = m_files.find(handle);
            if (it == m_files.end())
                return;
            if (it->second.fp)
                std::fclose(it->second.fp);
            m_files.erase(it);
        }

        int32_t memoryCard(const ps2x::iop::MemoryCardRequest &request) override
        {
            (void)request;
            return -1;
        }

        bool hasGuestFunction(uint32_t address) const override
        {
            return ps2_fn_known(address) != 0;
        }

        bool invokeGuestFunction(uint64_t callToken, uint32_t address,
                                 uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                                 uint32_t *resultAddress) override
        {
            (void)callToken;
            if (!ps2_fn_known(address))
                return false;
            ps2_ctx sub = m_activeCtx ? *m_activeCtx : ps2_cpu;
            sub.r[4].ud[0] = a0;
            sub.r[5].ud[0] = a1;
            sub.r[6].ud[0] = a2;
            sub.r[7].ud[0] = a3;
            ps2_dispatch(&sub, address);
            if (resultAddress)
                *resultAddress = sub.r[2].uw[0];
            return true;
        }

        void log(ps2x::iop::LogLevel level, std::string_view message) override
        {
            if (level == ps2x::iop::LogLevel::Debug && !ps2_verbose)
                return;
            const char *tag = "info";
            switch (level)
            {
            case ps2x::iop::LogLevel::Debug:   tag = "dbg";  break;
            case ps2x::iop::LogLevel::Info:    tag = "info"; break;
            case ps2x::iop::LogLevel::Warning: tag = "warn"; break;
            case ps2x::iop::LogLevel::Error:   tag = "err";  break;
            }
            ps2_log("iop-emu[%s]: %.*s", tag, static_cast<int>(message.size()), message.data());
        }

    private:
        std::string m_discPath;
        bool m_discIsDir = false;
        std::unordered_map<uint64_t, OpenHostFile> m_files;
        uint64_t m_nextFileHandle = 1u;
        uint32_t m_nextIopHandle = 0x100u;
        ps2_ctx *m_activeCtx = nullptr;

        std::mutex m_audioMutex;
        int16_t m_audioRing[kAudioRingFrames * 2u]{};
        size_t m_audioRead = 0u;
        size_t m_audioWrite = 0u;
        size_t m_audioCount = 0u;
        bool m_audioPrimed = false;
        uint32_t m_audioEmptyRuns = 0u;
        int16_t m_lastSampleL = 0;
        int16_t m_lastSampleR = 0;
        uint64_t m_audioProducedFrames = 0u;
        uint64_t m_audioNonZeroFrames = 0u;
        int32_t m_audioPeak = 0;
    };

    std::recursive_mutex g_iopMutex;
    std::unique_ptr<Ac5IopHost> g_host;
    std::unique_ptr<ps2x::iop::IopSubsystem> g_iop;
    std::atomic<int> g_enabled{-1};
    uint64_t g_rpcToken = 1u;
    uint64_t g_rpcHandled = 0u;
    uint64_t g_modLoaded = 0u;

    void ensureInitializedLocked()
    {
        if (!g_host)
            g_host = std::make_unique<Ac5IopHost>();
        if (!g_iop)
            g_iop = std::make_unique<ps2x::iop::IopSubsystem>(*g_host);
    }

    bool isIopAddress(uint32_t addr, uint32_t &iopPhys)
    {
        if (addr >= PS2_IOP_RAM_BASE && addr < PS2_IOP_RAM_BASE + PS2_IOP_RAM_SIZE)
        {
            iopPhys = addr - PS2_IOP_RAM_BASE;
            return true;
        }
        if (addr < PS2_IOP_RAM_SIZE)
        {
            iopPhys = addr;
            return true;
        }
        return false;
    }

    /* In mode 1 (hybrid), AC5 native HLE owns audio, file, CDVD, memcard, and pad.
     * In mode 2 (full-accuracy ps2xIOP), ONLY host-peripheral services stay host-owned:
     * memcard (MCSERV -> saves/card0.ps2), pad/SIO2 (PADMAN/DBCMAN/DEV -> SDL input),
     * and USB flightstick/wheel (USBD/FS2/LGDEV -> no OHCI hardware in ps2xIOP).
     * LIBSD, NUSOUND, NUFILE, NUSNDSTR, and CDVD all run inside ps2xIOP's R3000A + SPU2. */
    bool isHostOwnedRpcSid(uint32_t sid, int mode)
    {
        switch (sid)
        {
        case 0x80000100u: /* PADMAN */
        case 0x80000101u:
        case 0x8000010Fu:
        case 0x8000011Fu:
        case 0x80000210u: /* DEV (DualShock2 / DBC report -> host SDL input) */
        case 0x80000400u: /* MCSERV -> AC5 native ps2_memcard_rpc */
        case 0x80000480u: /* MCSERV DEV9 */
        case 0x80001300u: /* DBCMAN (SIO2/DualShock2 stack -> host SDL input) */
        case 0x8000131Bu:
        case 0x8000131Cu:
        case 0x046D046Du: /* LGDEV (USB wheel/joystick -> host stub) */
            return true;
        case 0x000695DDu: /* NUSNDSTR -> AC5 native nusound_rpc (mode 1 only) */
        case 0x4E554649u: /* NUFILE -> AC5 native nufile_rpc (mode 1 only) */
        case 0x80000592u: /* CDVD -> AC5 native ps2_hle_cdvd (mode 1 only) */
        case 0x80000593u:
        case 0x80000595u:
        case 0x80000597u:
        case 0x8000059Au:
        case 0x8000059Cu:
        case 0x80000701u: /* LIBSD / SDRDRV (mode 1 only) */
        case 0x80000704u:
        case 0x81000201u: /* NUSOUND -> AC5 native nusndstr_rpc (mode 1 only) */
            return mode < 2;
        default:
            return false;
        }
    }

    std::string normalizeModuleKey(std::string_view raw)
    {
        size_t start = 0;
        for (size_t i = 0; i < raw.size(); ++i)
        {
            if (raw[i] == '/' || raw[i] == '\\' || raw[i] == ':')
                start = i + 1;
        }
        std::string_view leaf = raw.substr(start);
        const size_t semi = leaf.find(';');
        if (semi != std::string_view::npos)
            leaf = leaf.substr(0, semi);
        const size_t dot = leaf.rfind('.');
        if (dot != std::string_view::npos)
            leaf = leaf.substr(0, dot);
        std::string out;
        out.reserve(leaf.size());
        for (char c : leaf)
        {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            out.push_back(c);
        }
        return out;
    }

    bool isHostOwnedModuleKey(std::string_view raw, int mode)
    {
        const std::string key = normalizeModuleKey(raw);
        if (key.empty())
            return false;
        static constexpr std::string_view kAlwaysOwned[] = {
            "mcman", "xmcman", "mcserv", "xmcserv",
            "padman", "xpadman", "sio2man", "xsio2man",
            "sio2d", "ds2u", "dbcman",
            "usbd", "fs2", "lgdev",
        };
        for (std::string_view owned : kAlwaysOwned)
        {
            if (key == owned || key.find(owned) != std::string::npos)
                return true;
        }
        if (mode >= 2)
            return false;
        static constexpr std::string_view kHybridOwned[] = {
            "cdvdman", "cdvdfsv", "cdvdstm",
            "libsd", "sdrdrv",
            "nusound", "nusndstr", "nufile",
            "nu_sound", "nu_sndstr", "nu_file",
            "lgdev",
        };
        for (std::string_view owned : kHybridOwned)
        {
            if (key == owned || key.find(owned) != std::string::npos)
                return true;
        }
        return false;
    }

    std::string readIrxIopmodName(uint32_t guest_addr)
    {
        uint8_t ehdr[52]{};
        if (!g_host || !g_host->readGuest(guest_addr, ehdr, sizeof(ehdr)))
            return {};
        if (ehdr[0] != 0x7Fu || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F')
            return {};
        auto rd16 = [](const uint8_t *p) -> uint16_t {
            return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        };
        auto rd32 = [](const uint8_t *p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        };
        const uint32_t phoff = rd32(ehdr + 28);
        const uint16_t phentsize = rd16(ehdr + 42);
        const uint16_t phnum = rd16(ehdr + 44);
        if (phentsize < 32u || phnum == 0u || phnum > 32u)
            return {};
        for (uint16_t i = 0; i < phnum; ++i)
        {
            uint8_t phdr[32]{};
            if (!g_host->readGuest(guest_addr + phoff + static_cast<uint32_t>(i) * phentsize,
                                   phdr, sizeof(phdr)))
                break;
            if (rd32(phdr + 0) != 0x70000080u) /* PT_MIPS_IOPMOD */
                continue;
            const uint32_t off = rd32(phdr + 4);
            const uint32_t sz = rd32(phdr + 16);
            if (sz <= 28u)
                return {};
            char namebuf[64]{};
            const size_t nread = std::min<size_t>(sizeof(namebuf) - 1u, sz - 28u);
            if (!g_host->readGuest(guest_addr + off + 28u, namebuf, nread))
                return {};
            namebuf[nread] = '\0';
            return std::string(namebuf);
        }
        return {};
    }
}

extern "C" {

int ps2_iop_emu_enabled(void)
{
    int v = g_enabled.load(std::memory_order_acquire);
    if (v < 0)
    {
        const char *e = std::getenv("PS2_IOP_EMU");
        if (!e || !*e || *e == '0')
            v = 0;
        else if (std::strcmp(e, "2") == 0 || std::strcmp(e, "full") == 0 || std::strcmp(e, "FULL") == 0)
            v = 2;
        else
            v = 1;
        g_enabled.store(v, std::memory_order_release);
    }
    return v;
}

void ps2_iop_emu_set_enabled(int mode)
{
    g_enabled.store(mode <= 0 ? 0 : (mode >= 2 ? 2 : 1), std::memory_order_release);
}

void ps2_iop_emu_init(const char *disc_path)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int mode = ps2_iop_emu_enabled();
        if (!mode)
            return;
        ensureInitializedLocked();
        g_host->setDiscPath(disc_path);
        g_host->resetHostState();
        g_iop->reset();
        g_rpcHandled = 0u;
        g_modLoaded = 0u;
        if (mode >= 2)
            ps2_log("iop-emu: ps2xIOP FULL-ACCURACY mode active (PS2_IOP_EMU=2; real R3000A audio/SPU2 + native 2MB IOP allocator; host MCSERV/PADMAN)");
        else
            ps2_log("iop-emu: ps2xIOP HYBRID mode active (PS2_IOP_EMU=1; separate AC5 HLE allocator for audio/file/cdvd/mc)");
    }
    catch (const std::exception &e)
    {
        ps2_log("iop-emu: init error: %s", e.what());
    }
    catch (...)
    {
        ps2_log("iop-emu: unknown init error");
    }
}

void ps2_iop_emu_reset(void)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!g_iop || !g_host)
            return;
        g_host->resetHostState();
        g_iop->reset();
    }
    catch (...)
    {
    }
}

void ps2_iop_emu_shutdown(void)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        g_iop.reset();
        if (g_host)
            g_host->resetHostState();
        g_host.reset();
    }
    catch (...)
    {
    }
}

void ps2_iop_emu_tick_ee_cycles(u64 ee_cycles)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!g_iop || !ps2_iop_emu_enabled())
            return;
        g_iop->runEeCycles(ee_cycles);
    }
    catch (...)
    {
    }
}

int ps2_iop_emu_load_module(const char *path, const void *args, u32 arg_size,
                            s32 *out_id, s32 *out_res)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int mode = ps2_iop_emu_enabled();
        if (!mode || !path)
            return 0;
        if (isHostOwnedModuleKey(path, mode))
            return 0;
        ensureInitializedLocked();
        const auto res = g_iop->loadModule(path, args, arg_size);
        if (!res.handled || res.moduleId < 0)
            return 0;
        g_modLoaded++;
        /* Let newly spawned module threads finish init & sceSifRegisterRpc before EE binds. */
        g_iop->runEeCycles(262144ull);
        if (out_id) *out_id = res.moduleId;
        if (out_res) *out_res = res.startResult;
        ps2_log("iop-emu: loaded IRX '%s' -> id=%d res=%d", path, res.moduleId, res.startResult);
        return 1;
    }
    catch (const std::exception &e)
    {
        ps2_log("iop-emu: loadModule '%s' exception: %s", path ? path : "", e.what());
        return 0;
    }
    catch (...)
    {
        return 0;
    }
}

int ps2_iop_emu_load_module_buf(u32 guest_addr, const void *args, u32 arg_size,
                                s32 *out_id, s32 *out_res)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int mode = ps2_iop_emu_enabled();
        if (!mode)
            return 0;
        ensureInitializedLocked();
        const std::string modName = readIrxIopmodName(guest_addr);
        if (!modName.empty() && isHostOwnedModuleKey(modName, mode))
        {
            ps2_log("iop-emu: yielding host-owned IRX buffer '%s' @%08X to AC5 native HLE",
                    modName.c_str(), guest_addr);
            return 0;
        }
        const auto res = g_iop->loadModuleBuffer(guest_addr, args, arg_size);
        if (!res.handled || res.moduleId < 0)
            return 0;
        g_modLoaded++;
        /* Let newly spawned module threads finish init & sceSifRegisterRpc before EE binds. */
        g_iop->runEeCycles(262144ull);
        if (out_id) *out_id = res.moduleId;
        if (out_res) *out_res = res.startResult;
        ps2_log("iop-emu: loaded IRX buffer @%08X -> id=%d res=%d",
                guest_addr, res.moduleId, res.startResult);
        return 1;
    }
    catch (const std::exception &e)
    {
        ps2_log("iop-emu: loadModuleBuffer @%08X exception: %s", guest_addr, e.what());
        return 0;
    }
    catch (...)
    {
        return 0;
    }
}

int ps2_iop_emu_stop_module(s32 module_id, s32 *out_res)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop)
            return 0;
        int32_t res = 0;
        if (!g_iop->stopModule(module_id, &res))
            return 0;
        if (out_res) *out_res = res;
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}

s32 ps2_iop_emu_find_module_by_addr(u32 iop_addr)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop)
            return -1;
        return g_iop->findModuleByAddress(iop_addr);
    }
    catch (...)
    {
        return -1;
    }
}

int ps2_iop_emu_can_bind_rpc(u32 sid)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int mode = ps2_iop_emu_enabled();
        if (!mode || !g_iop || isHostOwnedRpcSid(sid, mode))
            return 0;
        return g_iop->canBindRpc(sid) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

int ps2_iop_emu_call_rpc(ps2_ctx *ctx, u32 cd, u32 sid, u32 fno, u32 mode,
                         u32 send, u32 ssize, u32 recv, u32 rsize,
                         u32 endfn, u32 para, int *out_rc)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int emuMode = ps2_iop_emu_enabled();
        if (!emuMode || !g_iop || isHostOwnedRpcSid(sid, emuMode))
            return 0;
        if (!g_iop->canBindRpc(sid))
            return 0;

        ps2x::iop::RpcRequest req{};
        req.callToken = g_rpcToken++;
        req.clientAddress = cd;
        req.sid = sid;
        req.function = fno;
        req.mode = mode;
        req.send = {send, ssize};
        req.receive = {recv, rsize};
        req.endFunction = endfn;
        req.endParameter = para;

        g_host->setActiveGuestContext(ctx);
        const auto res = g_iop->handleRpc(req);
        g_host->setActiveGuestContext(nullptr);

        if (!res.handled)
            return 0;

        g_rpcHandled++;
        if ((mode & kSifRpcmNowait) && endfn &&
            res.callbackPolicy != ps2x::iop::CallbackPolicy::Suppress && ctx)
        {
            ps2_ctx sub = *ctx;
            sub.r[4].ud[0] = para;
            ps2_dispatch(&sub, endfn);
        }
        if (out_rc) *out_rc = 0;
        return 1;
    }
    catch (const std::exception &e)
    {
        ps2_log("iop-emu: RPC sid=%08X fno=%u exception: %s", sid, fno, e.what());
        return 0;
    }
    catch (...)
    {
        return 0;
    }
}

void ps2_iop_emu_on_sif_dma(u32 src, u32 dst, u32 size, int after)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop)
            return;
        uint32_t iopDst = dst;
        (void)isIopAddress(dst, iopDst);
        ps2x::iop::SifTransfer xfer{};
        xfer.kind = ps2x::iop::SifTransferKind::SetDma;
        xfer.phase = after ? ps2x::iop::SifTransferPhase::AfterCopy
                           : ps2x::iop::SifTransferPhase::BeforeCopy;
        xfer.sourceAddress = src;
        xfer.destinationAddress = iopDst;
        xfer.size = size;
        g_iop->onSifTransfer(xfer);
    }
    catch (...)
    {
    }
}

void ps2_iop_emu_on_get_other_data(u32 src, u32 dst, u32 size, int after)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop)
            return;
        uint32_t iopSrc = src;
        (void)isIopAddress(src, iopSrc);
        ps2x::iop::SifTransfer xfer{};
        xfer.kind = ps2x::iop::SifTransferKind::GetOtherData;
        xfer.phase = after ? ps2x::iop::SifTransferPhase::AfterCopy
                           : ps2x::iop::SifTransferPhase::BeforeCopy;
        xfer.sourceAddress = iopSrc;
        xfer.destinationAddress = dst;
        xfer.size = size;
        g_iop->onSifTransfer(xfer);
    }
    catch (...)
    {
    }
}

u32 ps2_iop_emu_alloc(u32 size, u32 align)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        const int mode = ps2_iop_emu_enabled();
        /* Mode 1 (hybrid): AC5 native HLE uses its own iop_heap[] (0x1C040000+)
         * completely separate from ps2xIOP's internal 2MB module heap.
         * Mode 2 (full-accuracy): return ps2xIOP's raw 2MB IOP physical address
         * (0x00010000..0x001FFFFF) so real R3000A audio/file IRXs can DMA directly. */
        if (mode < 2)
            return 0u;
        ensureInitializedLocked();
        return g_iop->allocateMemory(size, align ? align : 16u);
    }
    catch (...)
    {
        return 0u;
    }
}

int ps2_iop_emu_free(u32 addr)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (ps2_iop_emu_enabled() < 2 || !g_iop)
            return -1;
        uint32_t phys = 0u;
        if (!isIopAddress(addr, phys))
            return -1;
        return g_iop->freeMemory(phys) ? 0 : -1;
    }
    catch (...)
    {
        return -1;
    }
}

int ps2_iop_emu_read_mem(u32 iop_addr, void *dst, size_t size)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop || !dst)
            return 0;
        uint32_t phys = 0u;
        if (!isIopAddress(iop_addr, phys))
            return 0;
        return g_iop->readMemory(phys, dst, size) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

int ps2_iop_emu_write_mem(u32 iop_addr, const void *src, size_t size)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!ps2_iop_emu_enabled() || !g_iop || !src)
            return 0;
        uint32_t phys = 0u;
        if (!isIopAddress(iop_addr, phys))
            return 0;
        return g_iop->writeMemory(phys, src, size) ? 1 : 0;
    }
    catch (...)
    {
        return 0;
    }
}

u32 ps2_iop_emu_audio_mix(s16 *out, u32 frames)
{
    if (!ps2_iop_emu_enabled() || !g_host)
        return 0u;
    return g_host->mixAudio(out, frames);
}

void ps2_iop_emu_report(void)
{
    try
    {
        std::lock_guard<std::recursive_mutex> lock(g_iopMutex);
        if (!g_iop || !ps2_iop_emu_enabled())
            return;
        const auto snap = g_iop->debugSnapshot();
        uint64_t audFrames = 0, audNz = 0;
        int32_t audPeak = 0;
        if (g_host) g_host->audioStats(audFrames, audNz, audPeak);
        ps2_log("iop-emu: cycles=%llu insns=%llu modules=%u threads=%u rpc_servers=%u (loads=%llu rpcs=%llu) spu2=%llu/%llu frames peak=%d",
                static_cast<unsigned long long>(snap.emulatorCycles),
                static_cast<unsigned long long>(snap.emulatorInstructions),
                snap.emulatorLoadedModules,
                snap.emulatorThreads,
                snap.emulatorRpcServers,
                static_cast<unsigned long long>(g_modLoaded),
                static_cast<unsigned long long>(g_rpcHandled),
                static_cast<unsigned long long>(audNz),
                static_cast<unsigned long long>(audFrames),
                audPeak);
    }
    catch (...)
    {
    }
}

}
