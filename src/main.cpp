// presentmon-bridge: Stateless Windows CLI wrapper over Intel PresentMon Service SDK v3.x
// Emits Latency Lab-compatible PresentMon 2.x CSV + JSON-lines control protocol over stdout/stdin.

#include <windows.h>
#include <tlhelp32.h>

#include "PresentMonAPI.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

enum class StopReason : int {
    None = 0,
    Stdin = 1,
    Signal = 2,
    IdleTimeout = 3,
    FullscreenLost = 4,
};

const char* StopReasonToString(StopReason r) {
    switch (r) {
        case StopReason::Stdin:          return "stdin";
        case StopReason::Signal:         return "signal";
        case StopReason::IdleTimeout:    return "idle_timeout";
        case StopReason::FullscreenLost: return "fullscreen_lost";
        default:                         return "stdin";
    }
}

std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_startRequested{false};
std::atomic<int> g_stopReason{static_cast<int>(StopReason::None)};
std::mutex g_stdoutMutex;

void RequestStop(StopReason reason) {
    int expected = static_cast<int>(StopReason::None);
    g_stopReason.compare_exchange_strong(expected, static_cast<int>(reason));
    g_stopRequested.store(true);
}

// --- String & JSON Utilities ---

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return s;
}

std::string TrimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string CsvEscape(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) {
        return s;
    }
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::string FormatFixed(double val, int precision) {
    if (!std::isfinite(val)) {
        return "";
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << val;
    return oss.str();
}

void EmitJsonLine(const std::string& json) {
    std::lock_guard<std::mutex> lock(g_stdoutMutex);
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

const char* PmStatusToString(PM_STATUS st) {
    switch (st) {
        case PM_STATUS_SUCCESS:                       return "PM_STATUS_SUCCESS";
        case PM_STATUS_FAILURE:                       return "PM_STATUS_FAILURE";
        case PM_STATUS_BAD_ARGUMENT:                  return "PM_STATUS_BAD_ARGUMENT";
        case PM_STATUS_BAD_HANDLE:                    return "PM_STATUS_BAD_HANDLE";
        case PM_STATUS_SERVICE_ERROR:                 return "PM_STATUS_SERVICE_ERROR";
        case PM_STATUS_INVALID_ETL_FILE:              return "PM_STATUS_INVALID_ETL_FILE";
        case PM_STATUS_INVALID_PID:                   return "PM_STATUS_INVALID_PID";
        case PM_STATUS_ALREADY_TRACKING_PROCESS:      return "PM_STATUS_ALREADY_TRACKING_PROCESS";
        case PM_STATUS_UNABLE_TO_CREATE_NSM:          return "PM_STATUS_UNABLE_TO_CREATE_NSM";
        case PM_STATUS_INVALID_ADAPTER_ID:            return "PM_STATUS_INVALID_ADAPTER_ID";
        case PM_STATUS_OUT_OF_RANGE:                  return "PM_STATUS_OUT_OF_RANGE";
        case PM_STATUS_INSUFFICIENT_BUFFER:           return "PM_STATUS_INSUFFICIENT_BUFFER";
        case PM_STATUS_PIPE_ERROR:                    return "PM_STATUS_PIPE_ERROR";
        case PM_STATUS_SESSION_NOT_OPEN:              return "PM_STATUS_SESSION_NOT_OPEN";
        case PM_STATUS_MIDDLEWARE_MISSING_PATH:       return "PM_STATUS_MIDDLEWARE_MISSING_PATH";
        case PM_STATUS_NONEXISTENT_FILE_PATH:         return "PM_STATUS_NONEXISTENT_FILE_PATH";
        case PM_STATUS_MIDDLEWARE_INVALID_SIGNATURE:  return "PM_STATUS_MIDDLEWARE_INVALID_SIGNATURE";
        case PM_STATUS_MIDDLEWARE_MISSING_ENDPOINT:   return "PM_STATUS_MIDDLEWARE_MISSING_ENDPOINT";
        case PM_STATUS_MIDDLEWARE_VERSION_LOW:        return "PM_STATUS_MIDDLEWARE_VERSION_LOW";
        case PM_STATUS_MIDDLEWARE_VERSION_HIGH:       return "PM_STATUS_MIDDLEWARE_VERSION_HIGH";
        case PM_STATUS_MIDDLEWARE_SERVICE_MISMATCH:   return "PM_STATUS_MIDDLEWARE_SERVICE_MISMATCH";
        case PM_STATUS_QUERY_MALFORMED:               return "PM_STATUS_QUERY_MALFORMED";
        case PM_STATUS_MODE_MISMATCH:                 return "PM_STATUS_MODE_MISMATCH";
        case PM_STATUS_FEATURE_DISABLED:              return "PM_STATUS_FEATURE_DISABLED";
        default:                                      return "PM_STATUS_UNKNOWN";
    }
}

void EmitError(const std::string& code, const std::string& message) {
    std::ostringstream oss;
    oss << "{\"event\":\"error\",\"code\":\"" << JsonEscape(code)
        << "\",\"message\":\"" << JsonEscape(message) << "\"}";
    EmitJsonLine(oss.str());
}

const char* PresentModeToLabel(int32_t mode) {
    switch (mode) {
        case PM_PRESENT_MODE_UNKNOWN:                                   return "Unknown";
        case PM_PRESENT_MODE_HARDWARE_LEGACY_FLIP:                      return "Hardware: Legacy Flip";
        case PM_PRESENT_MODE_HARDWARE_LEGACY_COPY_TO_FRONT_BUFFER:      return "Hardware: Legacy Copy to Front Buffer";
        case PM_PRESENT_MODE_HARDWARE_INDEPENDENT_FLIP:                 return "Hardware: Independent Flip";
        case PM_PRESENT_MODE_COMPOSED_FLIP:                             return "Composed: Flip";
        case PM_PRESENT_MODE_COMPOSED_COPY_WITH_GPU_GDI:                return "Composed: Copy with GPU GDI";
        case PM_PRESENT_MODE_COMPOSED_COPY_WITH_CPU_GDI:                return "Composed: Copy with CPU GDI";
        case 7:                                                         return "Composed: Composition Atlas";
        case PM_PRESENT_MODE_HARDWARE_COMPOSED_INDEPENDENT_FLIP:        return "Hardware Composed: Independent Flip";
        default:                                                        return "Unknown";
    }
}

const char* RuntimeToLabel(int32_t rt) {
    switch (rt) {
        case PM_GRAPHICS_RUNTIME_DXGI: return "DXGI";
        case PM_GRAPHICS_RUNTIME_D3D9: return "D3D9";
        default:                       return "Unknown";
    }
}

const char* FrameTypeToLabel(int32_t ft) {
    switch (ft) {
        case PM_FRAME_TYPE_NOT_SET:      return "NotSet";
        case PM_FRAME_TYPE_UNSPECIFIED:  return "NotSet";
        case PM_FRAME_TYPE_APPLICATION:  return "Application";
        case PM_FRAME_TYPE_REPEATED:     return "Repeated";
        case PM_FRAME_TYPE_INTEL_XEFG:   return "Intel_XeFG";
        case PM_FRAME_TYPE_AMD_AFMF:     return "AMD_AFMF";
        default:                         return "Generated";
    }
}

const char* VendorToLabel(PM_DEVICE_VENDOR v) {
    switch (v) {
        case PM_DEVICE_VENDOR_INTEL:  return "Intel";
        case PM_DEVICE_VENDOR_NVIDIA: return "NVIDIA";
        case PM_DEVICE_VENDOR_AMD:    return "AMD";
        default:                      return "Unknown";
    }
}

// --- Console Ctrl+C & Stdin Control Thread ---

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            RequestStop(StopReason::Signal);
            return TRUE;
        default:
            return FALSE;
    }
}

void StdinReaderWorker() {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD fileType = (hIn != INVALID_HANDLE_VALUE && hIn != nullptr) ? GetFileType(hIn) : FILE_TYPE_UNKNOWN;
    const bool stopOnEof = (fileType == FILE_TYPE_PIPE);

    char buf[1024];
    while (!g_stopRequested.load()) {
        if (std::fgets(buf, sizeof(buf), stdin) == nullptr) {
            if (stopOnEof) {
                RequestStop(StopReason::Stdin);
            }
            break;
        }
        std::string line = ToLowerAscii(TrimAscii(buf));
        if (line == "start" || line == "begin" || line == "record" ||
            line.find("\"start\"") != std::string::npos) {
            g_startRequested.store(true);
        } else if (line == "stop" || line == "quit" || line == "exit" ||
            line.find("\"stop\"") != std::string::npos) {
            RequestStop(StopReason::Stdin);
            break;
        }
    }
}

// --- Win32 Process Enumeration ---

struct ProcessCandidate {
    uint32_t pid = 0;
    std::string exeName;
};

std::vector<ProcessCandidate> FindProcessesByName(const std::string& targetName) {
    std::vector<ProcessCandidate> matches;
    std::string targetLower = ToLowerAscii(targetName);
    std::string targetWithExe = targetLower;
    if (targetWithExe.size() < 4 || targetWithExe.substr(targetWithExe.size() - 4) != ".exe") {
        targetWithExe += ".exe";
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return matches;
    }

    PROCESSENTRY32 pe{};
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            std::string exe = pe.szExeFile;
            std::string exeLower = ToLowerAscii(exe);
            if (exeLower == targetLower || exeLower == targetWithExe) {
                matches.push_back({static_cast<uint32_t>(pe.th32ProcessID), exe});
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return matches;
}

bool IsPidAlive(uint32_t pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        // Fallback: check process snapshot in case of elevated process access restriction
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return false;
        }
        PROCESSENTRY32 pe{};
        pe.dwSize = sizeof(pe);
        bool found = false;
        if (Process32First(snap, &pe)) {
            do {
                if (static_cast<uint32_t>(pe.th32ProcessID) == pid) {
                    found = true;
                    break;
                }
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
        return found;
    }
    DWORD exitCode = 0;
    BOOL ok = GetExitCodeProcess(hProc, &exitCode);
    CloseHandle(hProc);
    return ok && (exitCode == STILL_ACTIVE);
}

struct WindowRectSize {
    int width = 0;
    int height = 0;
};

std::string FormatSwapChainHex(uint64_t addr) {
    char hbuf[32];
    std::snprintf(hbuf, sizeof(hbuf), "0x%016llx", static_cast<unsigned long long>(addr));
    return hbuf;
}

std::optional<WindowRectSize> FindFullscreenWindowForPid(uint32_t targetPid) {
    struct EnumCtx {
        uint32_t pid = 0;
        std::optional<WindowRectSize> match;
    } ctx{targetPid, std::nullopt};

    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lParam);
            if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
                return TRUE;
            }
            DWORD winPid = 0;
            GetWindowThreadProcessId(hwnd, &winPid);
            if (static_cast<uint32_t>(winPid) != c->pid) {
                return TRUE;
            }
            RECT rc{};
            if (!GetWindowRect(hwnd, &rc)) {
                return TRUE;
            }
            int w = static_cast<int>(rc.right - rc.left);
            int h = static_cast<int>(rc.bottom - rc.top);
            if (w <= 0 || h <= 0) {
                return TRUE;
            }
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (!mon) {
                return TRUE;
            }
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoA(mon, &mi)) {
                return TRUE;
            }
            int monW = static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left);
            int monH = static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top);
            if (monW > 0 && monH > 0 && w >= monW && h >= monH) {
                c->match = WindowRectSize{w, h};
                return FALSE;  // Found matching fullscreen window
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.match;
}

void EnablePerMonitorDpiAwareness() {
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (!user32) return;
    using SetDpiFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto fn = reinterpret_cast<SetDpiFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

struct SwapChainGateState {
    std::deque<double> timestampsMs;

    bool PushAndCheck(double tsMs, double windowMs, size_t requiredFrames, double maxGapMs, double& outFps, std::optional<double> fallbackFrameMs) {
        if (!timestampsMs.empty()) {
            double gap = tsMs - timestampsMs.back();
            if (gap > maxGapMs || gap < -5000.0) {
                timestampsMs.clear();
            }
        }
        timestampsMs.push_back(tsMs);
        while (!timestampsMs.empty() && (tsMs - timestampsMs.front()) > windowMs) {
            timestampsMs.pop_front();
        }
        if (timestampsMs.size() >= requiredFrames) {
            if (timestampsMs.size() >= 2) {
                double spanMs = timestampsMs.back() - timestampsMs.front();
                if (spanMs > 1.0) {
                    outFps = static_cast<double>(timestampsMs.size() - 1) / (spanMs / 1000.0);
                    return true;
                }
            }
            if (fallbackFrameMs.has_value() && *fallbackFrameMs > 0.0) {
                outFps = 1000.0 / *fallbackFrameMs;
            } else {
                outFps = 0.0;
            }
            return true;
        }
        return false;
    }
};

// --- Introspection & Metric Reading Helpers ---

struct MetricMeta {
    PM_METRIC id = PM_METRIC_COUNT_;
    PM_METRIC_TYPE type = PM_METRIC_TYPE_DYNAMIC;
    PM_UNIT unit = PM_UNIT_DIMENSIONLESS;
    PM_DATA_TYPE frameType = PM_DATA_TYPE_VOID;
    PM_DATA_TYPE polledType = PM_DATA_TYPE_VOID;
    PM_ENUM enumId = PM_ENUM_NULL_ENUM;
    std::vector<PM_STAT> supportedStats;
    std::unordered_map<uint32_t, PM_METRIC_AVAILABILITY> deviceAvail;
};

struct DeviceMeta {
    uint32_t id = 0;
    PM_DEVICE_TYPE type = PM_DEVICE_TYPE_INDEPENDENT;
    PM_DEVICE_VENDOR vendor = PM_DEVICE_VENDOR_UNKNOWN;
    std::string name;
};

struct IntrospectionCache {
    std::unordered_map<int, MetricMeta> metrics;
    std::vector<DeviceMeta> devices;
    std::unordered_map<int, std::unordered_map<int, std::string>> enumNames;
    uint32_t selectedGpuId = 0;
    std::string selectedGpuName = "Unknown";
    std::string selectedGpuVendor = "Unknown";
    uint32_t systemDeviceId = 0;

    bool Load(PM_SESSION_HANDLE session, std::string& errOut) {
        const PM_INTROSPECTION_ROOT* root = nullptr;
        PM_STATUS st = pmGetIntrospectionRoot(session, &root);
        if (st != PM_STATUS_SUCCESS || !root) {
            errOut = std::string("pmGetIntrospectionRoot failed: ") + PmStatusToString(st);
            return false;
        }

        metrics.clear();
        devices.clear();
        enumNames.clear();

        if (root->pEnums && root->pEnums->pData) {
            for (size_t i = 0; i < root->pEnums->size; ++i) {
                const auto* en = static_cast<const PM_INTROSPECTION_ENUM*>(root->pEnums->pData[i]);
                if (!en || !en->pKeys || !en->pKeys->pData) continue;
                auto& tbl = enumNames[static_cast<int>(en->id)];
                for (size_t k = 0; k < en->pKeys->size; ++k) {
                    const auto* key = static_cast<const PM_INTROSPECTION_ENUM_KEY*>(en->pKeys->pData[k]);
                    if (!key) continue;
                    const char* nm = (key->pName && key->pName->pData)
                        ? key->pName->pData
                        : ((key->pShortName && key->pShortName->pData) ? key->pShortName->pData : nullptr);
                    if (nm) {
                        tbl[key->id] = nm;
                    }
                }
            }
        }

        if (root->pDevices && root->pDevices->pData) {
            for (size_t i = 0; i < root->pDevices->size; ++i) {
                const auto* dev = static_cast<const PM_INTROSPECTION_DEVICE*>(root->pDevices->pData[i]);
                if (!dev) continue;
                DeviceMeta dm;
                dm.id = dev->id;
                dm.type = dev->type;
                dm.vendor = dev->vendor;
                if (dev->pName && dev->pName->pData) {
                    dm.name = dev->pName->pData;
                }
                devices.push_back(dm);
                if (dev->type == PM_DEVICE_TYPE_SYSTEM) {
                    systemDeviceId = dev->id;
                }
            }
        }

        if (root->pMetrics && root->pMetrics->pData) {
            for (size_t i = 0; i < root->pMetrics->size; ++i) {
                const auto* m = static_cast<const PM_INTROSPECTION_METRIC*>(root->pMetrics->pData[i]);
                if (!m) continue;
                MetricMeta mm;
                mm.id = m->id;
                mm.type = m->type;
                mm.unit = m->unit;
                if (m->pTypeInfo) {
                    mm.frameType = m->pTypeInfo->frameType;
                    mm.polledType = m->pTypeInfo->polledType;
                    mm.enumId = m->pTypeInfo->enumId;
                }
                if (m->pStatInfo && m->pStatInfo->pData) {
                    for (size_t s = 0; s < m->pStatInfo->size; ++s) {
                        const auto* si = static_cast<const PM_INTROSPECTION_STAT_INFO*>(m->pStatInfo->pData[s]);
                        if (si) {
                            mm.supportedStats.push_back(si->stat);
                        }
                    }
                }
                if (m->pDeviceMetricInfo && m->pDeviceMetricInfo->pData) {
                    for (size_t d = 0; d < m->pDeviceMetricInfo->size; ++d) {
                        const auto* dmi = static_cast<const PM_INTROSPECTION_DEVICE_METRIC_INFO*>(
                            m->pDeviceMetricInfo->pData[d]);
                        if (dmi) {
                            mm.deviceAvail[dmi->deviceId] = dmi->availability;
                        }
                    }
                }
                metrics[static_cast<int>(mm.id)] = std::move(mm);
            }
        }

        pmFreeIntrospectionRoot(root);

        // Select the best graphics adapter (most available GPU telemetry metrics)
        const PM_METRIC probeMetrics[] = {
            PM_METRIC_GPU_POWER,
            PM_METRIC_GPU_CARD_POWER,
            PM_METRIC_GPU_UTILIZATION,
            PM_METRIC_GPU_TEMPERATURE,
            PM_METRIC_GPU_FREQUENCY,
            PM_METRIC_GPU_MEM_USED,
        };
        int bestScore = -1;
        for (const auto& dev : devices) {
            if (dev.type != PM_DEVICE_TYPE_GRAPHICS_ADAPTER) continue;
            int score = 0;
            for (PM_METRIC pm : probeMetrics) {
                if (IsAvailable(pm, dev.id)) {
                    score += 10;
                }
            }
            if (dev.vendor == PM_DEVICE_VENDOR_NVIDIA ||
                dev.vendor == PM_DEVICE_VENDOR_AMD ||
                dev.vendor == PM_DEVICE_VENDOR_INTEL) {
                score += 2;
            }
            std::string lowerName = ToLowerAscii(dev.name);
            if (lowerName.find("microsoft basic") != std::string::npos) {
                score -= 50;
            }
            if (score > bestScore) {
                bestScore = score;
                selectedGpuId = dev.id;
                selectedGpuName = dev.name.empty() ? "Graphics Adapter" : dev.name;
                selectedGpuVendor = VendorToLabel(dev.vendor);
            }
        }
        return true;
    }

    const MetricMeta* FindMetric(PM_METRIC m) const {
        auto it = metrics.find(static_cast<int>(m));
        return (it != metrics.end()) ? &it->second : nullptr;
    }

    bool IsAvailable(PM_METRIC m, uint32_t devId) const {
        const auto* mm = FindMetric(m);
        if (!mm) return false;
        auto it = mm->deviceAvail.find(devId);
        return it != mm->deviceAvail.end() && it->second == PM_METRIC_AVAILABILITY_AVAILABLE;
    }

    std::optional<uint32_t> ResolveDeviceForMetric(PM_METRIC m, bool preferGpu) const {
        const auto* mm = FindMetric(m);
        if (!mm) return std::nullopt;
        if (preferGpu && selectedGpuId != 0 && IsAvailable(m, selectedGpuId)) {
            return selectedGpuId;
        }
        if (IsAvailable(m, 0)) {
            return 0u;
        }
        if (systemDeviceId != 0 && IsAvailable(m, systemDeviceId)) {
            return systemDeviceId;
        }
        for (const auto& kv : mm->deviceAvail) {
            if (kv.second == PM_METRIC_AVAILABILITY_AVAILABLE) {
                return kv.first;
            }
        }
        return std::nullopt;
    }

    PM_STAT PickPolledStat(PM_METRIC m) const {
        const auto* mm = FindMetric(m);
        if (!mm || mm->supportedStats.empty()) return PM_STAT_AVG;
        for (PM_STAT desired : {PM_STAT_AVG, PM_STAT_NEWEST_POINT, PM_STAT_MID_POINT, PM_STAT_NONE}) {
            if (std::find(mm->supportedStats.begin(), mm->supportedStats.end(), desired) != mm->supportedStats.end()) {
                return desired;
            }
        }
        return mm->supportedStats.front();
    }
};

double ReadNumericBlob(const uint8_t* blob, uint64_t offset, PM_DATA_TYPE dt) {
    switch (dt) {
        case PM_DATA_TYPE_DOUBLE: {
            double v = 0.0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return v;
        }
        case PM_DATA_TYPE_INT32: {
            int32_t v = 0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return static_cast<double>(v);
        }
        case PM_DATA_TYPE_UINT32: {
            uint32_t v = 0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return static_cast<double>(v);
        }
        case PM_DATA_TYPE_UINT64: {
            uint64_t v = 0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return static_cast<double>(v);
        }
        case PM_DATA_TYPE_BOOL: {
            uint8_t v = 0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return v ? 1.0 : 0.0;
        }
        case PM_DATA_TYPE_ENUM: {
            int32_t v = 0;
            std::memcpy(&v, blob + offset, sizeof(v));
            return static_cast<double>(v);
        }
        default:
            return std::numeric_limits<double>::quiet_NaN();
    }
}

uint64_t ReadUint64Blob(const uint8_t* blob, uint64_t offset, PM_DATA_TYPE dt) {
    if (dt == PM_DATA_TYPE_UINT64) {
        uint64_t v = 0;
        std::memcpy(&v, blob + offset, sizeof(v));
        return v;
    }
    if (dt == PM_DATA_TYPE_UINT32) {
        uint32_t v = 0;
        std::memcpy(&v, blob + offset, sizeof(v));
        return v;
    }
    if (dt == PM_DATA_TYPE_INT32 || dt == PM_DATA_TYPE_ENUM) {
        int32_t v = 0;
        std::memcpy(&v, blob + offset, sizeof(v));
        return static_cast<uint64_t>(v);
    }
    return 0;
}

int32_t ReadEnumBlob(const uint8_t* blob, uint64_t offset) {
    int32_t v = 0;
    std::memcpy(&v, blob + offset, sizeof(v));
    return v;
}

bool ReadBoolBlob(const uint8_t* blob, uint64_t offset, PM_DATA_TYPE dt) {
    if (dt == PM_DATA_TYPE_BOOL) {
        uint8_t v = 0;
        std::memcpy(&v, blob + offset, sizeof(v));
        return v != 0;
    }
    double d = ReadNumericBlob(blob, offset, dt);
    return std::isfinite(d) && d != 0.0;
}

// Unit conversion helpers so CSV columns match latency-lab/parsers/presentmon.py exactly
double ConvertToSeconds(double val, PM_UNIT unit) {
    if (!std::isfinite(val)) return val;
    switch (unit) {
        case PM_UNIT_MILLISECONDS: return val / 1000.0;
        case PM_UNIT_MICROSECONDS: return val / 1000000.0;
        case PM_UNIT_MINUTES:      return val * 60.0;
        default:                   return val;
    }
}

double ConvertToMilliseconds(double val, PM_UNIT unit) {
    if (!std::isfinite(val)) return val;
    switch (unit) {
        case PM_UNIT_SECONDS:      return val * 1000.0;
        case PM_UNIT_MICROSECONDS: return val / 1000.0;
        default:                   return val;
    }
}

double ConvertToWatts(double val, PM_UNIT unit) {
    if (!std::isfinite(val)) return val;
    switch (unit) {
        case PM_UNIT_MILLIWATTS: return val / 1000.0;
        case PM_UNIT_KILOWATTS:  return val * 1000.0;
        default:                 return val;
    }
}

double ConvertToMHz(double val, PM_UNIT unit) {
    if (!std::isfinite(val)) return val;
    switch (unit) {
        case PM_UNIT_HERTZ:     return val / 1000000.0;
        case PM_UNIT_KILOHERTZ: return val / 1000.0;
        case PM_UNIT_GIGAHERTZ: return val * 1000.0;
        default:                return val;
    }
}

double ConvertToBytes(double val, PM_UNIT unit) {
    if (!std::isfinite(val)) return val;
    switch (unit) {
        case PM_UNIT_KILOBYTES: return val * 1024.0;
        case PM_UNIT_MEGABYTES: return val * 1024.0 * 1024.0;
        case PM_UNIT_GIGABYTES: return val * 1024.0 * 1024.0 * 1024.0;
        default:                return val;
    }
}

// --- Running Telemetry Accumulator ---

struct TelemetryStat {
    double sum = 0.0;
    double minVal = std::numeric_limits<double>::infinity();
    double maxVal = -std::numeric_limits<double>::infinity();
    double latest = std::numeric_limits<double>::quiet_NaN();
    uint64_t count = 0;

    void Push(double v, bool positiveOnly = true) {
        if (!std::isfinite(v)) return;
        if (positiveOnly && v <= 0.0) return;
        if (!positiveOnly && v < 0.0) return;
        latest = v;
        sum += v;
        minVal = std::min(minVal, v);
        maxVal = std::max(maxVal, v);
        ++count;
    }

    bool HasData() const { return count > 0; }
    double Mean() const { return count > 0 ? (sum / static_cast<double>(count)) : std::numeric_limits<double>::quiet_NaN(); }
};

struct TelemetrySnapshot {
    TelemetryStat gpuPowerW;
    TelemetryStat gpuLoadPct;
    TelemetryStat gpuTempC;
    TelemetryStat gpuClockMhz;
    TelemetryStat vramBytes;
    TelemetryStat cpuLoadPct;
    TelemetryStat cpuClockMhz;
    TelemetryStat cpuPowerW;
    TelemetryStat cpuTempC;
    uint64_t pollCount = 0;

    std::string SummaryJson() const {
        std::ostringstream oss;
        oss << "{";
        bool first = true;
        auto addNum = [&](const char* key, double v, int prec) {
            if (!std::isfinite(v)) return;
            if (!first) oss << ",";
            first = false;
            oss << "\"" << key << "\":" << FormatFixed(v, prec);
        };
        if (gpuPowerW.HasData())   addNum("avg_gpu_power_w", gpuPowerW.Mean(), 2);
        if (gpuLoadPct.HasData())  addNum("avg_gpu_load_pct", gpuLoadPct.Mean(), 2);
        if (gpuTempC.HasData())    addNum("avg_gpu_temp_c", gpuTempC.Mean(), 2);
        if (gpuClockMhz.HasData()) addNum("avg_gpu_clock_mhz", gpuClockMhz.Mean(), 1);
        if (vramBytes.HasData()) {
            addNum("avg_vram_used_mb", vramBytes.Mean() / (1024.0 * 1024.0), 2);
        }
        if (cpuLoadPct.HasData())  addNum("avg_cpu_load_pct", cpuLoadPct.Mean(), 2);
        if (cpuClockMhz.HasData()) addNum("avg_cpu_clock_mhz", cpuClockMhz.Mean(), 1);
        if (cpuPowerW.HasData())   addNum("avg_cpu_power_w", cpuPowerW.Mean(), 2);
        if (cpuTempC.HasData())    addNum("avg_cpu_temp_c", cpuTempC.Mean(), 2);
        if (!first) oss << ",";
        oss << "\"poll_count\":" << pollCount;
        oss << "}";
        return oss.str();
    }
};

// --- Query Definitions ---

enum class FrameField {
    SwapChain,
    PresentRuntime,
    SyncInterval,
    AllowsTearing,
    PresentMode,
    FrameType,
    Dropped,
    TimeInSeconds,
    MsBetweenPresents,
    MsInPresentAPI,
    MsBetweenDisplayChange,
    MsUntilDisplayed,
    MsRenderPresentLatency,
    MsGpuLatency,
    MsGpuBusy,
    MsGpuWait,
    MsCpuBusy,
    MsCpuWait,
    MsClickToPhotonLatency,
    MsAllInputToPhotonLatency,
    MsPcLatency,
    InstrumentedLatency,
    MsAnimationError,
    MsFlipDelay,
    PsoCompileCount,
    MsPsoCompileTime,
};

struct RegisteredFrameSlot {
    FrameField field;
    PM_METRIC metric;
    PM_DATA_TYPE dataType;
    PM_UNIT unit;
    size_t elemIndex;
};

enum class DynField {
    GpuPower,
    GpuUtilization,
    GpuTemperature,
    GpuFrequency,
    GpuMemUsed,
    CpuUtilization,
    CpuFrequency,
    CpuPower,
    CpuTemperature,
};

struct RegisteredDynSlot {
    DynField field;
    PM_METRIC metric;
    PM_DATA_TYPE dataType;
    PM_UNIT unit;
    size_t elemIndex;
};

struct BridgeSession {
    PM_SESSION_HANDLE session = nullptr;
    IntrospectionCache intro;

    PM_FRAME_QUERY_HANDLE frameQuery = nullptr;
    std::vector<PM_QUERY_ELEMENT> frameElems;
    std::vector<RegisteredFrameSlot> frameSlots;
    std::unordered_map<int, size_t> frameSlotByField;
    uint32_t frameBlobSize = 0;

    PM_DYNAMIC_QUERY_HANDLE dynQuery = nullptr;
    std::vector<PM_QUERY_ELEMENT> dynElems;
    std::vector<RegisteredDynSlot> dynSlots;
    uint32_t dynBlobSize = 0;

    std::string apiVersionStr = "unknown";

    void Close() {
        if (frameQuery) {
            pmFreeFrameQuery(frameQuery);
            frameQuery = nullptr;
        }
        if (dynQuery) {
            pmFreeDynamicQuery(dynQuery);
            dynQuery = nullptr;
        }
        if (session) {
            pmCloseSession(session);
            session = nullptr;
        }
        frameElems.clear();
        frameSlots.clear();
        frameSlotByField.clear();
        frameBlobSize = 0;
        dynElems.clear();
        dynSlots.clear();
        dynBlobSize = 0;
    }

    ~BridgeSession() { Close(); }

    bool OpenAndRegister(uint32_t pollMs, std::string& errCode, std::string& errMsg) {
        Close();

        PM_STATUS st = pmOpenSession(&session);
        if (st != PM_STATUS_SUCCESS || !session) {
            errCode = PmStatusToString(st);
            errMsg = std::string("Failed to connect to PresentMonSharedService via pmOpenSession: ") + errCode;
            return false;
        }

        PM_VERSION ver{};
        if (pmGetApiVersion(&ver) == PM_STATUS_SUCCESS) {
            std::ostringstream vss;
            vss << ver.major << "." << ver.minor << "." << ver.patch;
            apiVersionStr = vss.str();
        }

        uint32_t clampedPoll = std::max<uint32_t>(PM_TELEMETRY_PERIOD_MIN, std::min<uint32_t>(PM_TELEMETRY_PERIOD_MAX, pollMs));
        pmSetTelemetryPollingPeriod(session, 0, clampedPoll);
        pmSetEtwFlushPeriod(session, 20);

        std::string introErr;
        if (!intro.Load(session, introErr)) {
            errCode = "INTROSPECTION_FAILED";
            errMsg = introErr;
            Close();
            return false;
        }

        if (!RegisterFrameQuery(errCode, errMsg)) {
            Close();
            return false;
        }

        // Dynamic telemetry is best-effort: log warning-free if zero sensors are available on a headless box
        RegisterDynamicQuery(clampedPoll);
        return true;
    }

    bool RegisterFrameQuery(std::string& errCode, std::string& errMsg) {
        struct Spec {
            FrameField field;
            PM_METRIC primary;
            PM_METRIC fallback;
        };
        const Spec specs[] = {
            {FrameField::SwapChain,                PM_METRIC_SWAP_CHAIN_ADDRESS,          PM_METRIC_COUNT_},
            {FrameField::PresentRuntime,           PM_METRIC_PRESENT_RUNTIME,             PM_METRIC_COUNT_},
            {FrameField::SyncInterval,             PM_METRIC_SYNC_INTERVAL,               PM_METRIC_COUNT_},
            {FrameField::AllowsTearing,            PM_METRIC_ALLOWS_TEARING,              PM_METRIC_COUNT_},
            {FrameField::PresentMode,              PM_METRIC_PRESENT_MODE,                PM_METRIC_COUNT_},
            {FrameField::FrameType,                PM_METRIC_FRAME_TYPE,                  PM_METRIC_COUNT_},
            {FrameField::Dropped,                  PM_METRIC_DROPPED_FRAMES,              PM_METRIC_COUNT_},
            {FrameField::TimeInSeconds,            PM_METRIC_CPU_START_TIME,              PM_METRIC_PRESENT_START_TIME},
            {FrameField::MsBetweenPresents,        PM_METRIC_BETWEEN_PRESENTS,            PM_METRIC_CPU_FRAME_TIME},
            {FrameField::MsInPresentAPI,           PM_METRIC_IN_PRESENT_API,              PM_METRIC_COUNT_},
            {FrameField::MsBetweenDisplayChange,   PM_METRIC_BETWEEN_DISPLAY_CHANGE,      PM_METRIC_DISPLAYED_TIME},
            {FrameField::MsUntilDisplayed,         PM_METRIC_UNTIL_DISPLAYED,             PM_METRIC_DISPLAY_LATENCY},
            {FrameField::MsRenderPresentLatency,   PM_METRIC_RENDER_PRESENT_LATENCY,      PM_METRIC_COUNT_},
            {FrameField::MsGpuLatency,             PM_METRIC_GPU_LATENCY,                 PM_METRIC_COUNT_},
            {FrameField::MsGpuBusy,                PM_METRIC_GPU_BUSY,                    PM_METRIC_GPU_TIME},
            {FrameField::MsGpuWait,                PM_METRIC_GPU_WAIT,                    PM_METRIC_COUNT_},
            {FrameField::MsCpuBusy,                PM_METRIC_CPU_BUSY,                    PM_METRIC_COUNT_},
            {FrameField::MsCpuWait,                PM_METRIC_CPU_WAIT,                    PM_METRIC_COUNT_},
            {FrameField::MsClickToPhotonLatency,   PM_METRIC_CLICK_TO_PHOTON_LATENCY,     PM_METRIC_COUNT_},
            {FrameField::MsAllInputToPhotonLatency,PM_METRIC_ALL_INPUT_TO_PHOTON_LATENCY, PM_METRIC_COUNT_},
            {FrameField::MsPcLatency,              PM_METRIC_PC_LATENCY,                  PM_METRIC_COUNT_},
            {FrameField::InstrumentedLatency,      PM_METRIC_INSTRUMENTED_LATENCY,        PM_METRIC_COUNT_},
            {FrameField::MsAnimationError,         PM_METRIC_ANIMATION_ERROR,             PM_METRIC_COUNT_},
            {FrameField::MsFlipDelay,              PM_METRIC_FLIP_DELAY,                  PM_METRIC_COUNT_},
            {FrameField::PsoCompileCount,          PM_METRIC_PSO_COMPILE_COUNT,           PM_METRIC_COUNT_},
            {FrameField::MsPsoCompileTime,         PM_METRIC_PSO_COMPILE_TIME,            PM_METRIC_COUNT_},
        };

        for (const auto& sp : specs) {
            PM_METRIC chosen = PM_METRIC_COUNT_;
            uint32_t devId = 0;
            const MetricMeta* chosenMeta = nullptr;

            for (PM_METRIC cand : {sp.primary, sp.fallback}) {
                if (cand == PM_METRIC_COUNT_) continue;
                const auto* mm = intro.FindMetric(cand);
                if (!mm) continue;
                if (mm->frameType == PM_DATA_TYPE_VOID) continue;
                if (mm->type != PM_METRIC_TYPE_FRAME_EVENT && mm->type != PM_METRIC_TYPE_DYNAMIC_FRAME) continue;
                auto devOpt = intro.ResolveDeviceForMetric(cand, false);
                if (!devOpt.has_value()) continue;
                chosen = cand;
                devId = *devOpt;
                chosenMeta = mm;
                break;
            }
            if (!chosenMeta) continue;

            PM_QUERY_ELEMENT elem{};
            elem.metric = chosen;
            elem.stat = PM_STAT_NONE;
            elem.deviceId = devId;
            elem.arrayIndex = 0;

            size_t idx = frameElems.size();
            frameElems.push_back(elem);
            frameSlots.push_back({sp.field, chosen, chosenMeta->frameType, chosenMeta->unit, idx});
            frameSlotByField[static_cast<int>(sp.field)] = frameSlots.size() - 1;
        }

        if (frameElems.empty()) {
            errCode = "NO_FRAME_METRICS";
            errMsg = "No compatible frame metrics were reported available by PresentMon introspection.";
            return false;
        }

        PM_STATUS st = pmRegisterFrameQuery(
            session,
            &frameQuery,
            frameElems.data(),
            static_cast<uint64_t>(frameElems.size()),
            &frameBlobSize);
        if (st != PM_STATUS_SUCCESS || !frameQuery || frameBlobSize == 0) {
            errCode = PmStatusToString(st);
            errMsg = std::string("pmRegisterFrameQuery failed: ") + errCode;
            return false;
        }
        return true;
    }

    void RegisterDynamicQuery(uint32_t pollMs) {
        struct DynSpec {
            DynField field;
            PM_METRIC primary;
            PM_METRIC fallback;
            bool isGpu;
        };
        const DynSpec specs[] = {
            {DynField::GpuPower,       PM_METRIC_GPU_POWER,       PM_METRIC_GPU_CARD_POWER, true},
            {DynField::GpuUtilization, PM_METRIC_GPU_UTILIZATION, PM_METRIC_COUNT_,         true},
            {DynField::GpuTemperature, PM_METRIC_GPU_TEMPERATURE, PM_METRIC_COUNT_,         true},
            {DynField::GpuFrequency,   PM_METRIC_GPU_FREQUENCY,   PM_METRIC_COUNT_,         true},
            {DynField::GpuMemUsed,     PM_METRIC_GPU_MEM_USED,    PM_METRIC_COUNT_,         true},
            {DynField::CpuUtilization, PM_METRIC_CPU_UTILIZATION, PM_METRIC_COUNT_,         false},
            {DynField::CpuFrequency,   PM_METRIC_CPU_FREQUENCY,   PM_METRIC_COUNT_,         false},
            {DynField::CpuPower,       PM_METRIC_CPU_POWER,       PM_METRIC_COUNT_,         false},
            {DynField::CpuTemperature, PM_METRIC_CPU_TEMPERATURE, PM_METRIC_COUNT_,         false},
        };

        for (const auto& sp : specs) {
            PM_METRIC chosen = PM_METRIC_COUNT_;
            uint32_t devId = 0;
            const MetricMeta* chosenMeta = nullptr;

            for (PM_METRIC cand : {sp.primary, sp.fallback}) {
                if (cand == PM_METRIC_COUNT_) continue;
                const auto* mm = intro.FindMetric(cand);
                if (!mm || mm->polledType == PM_DATA_TYPE_VOID) continue;
                auto devOpt = intro.ResolveDeviceForMetric(cand, sp.isGpu);
                if (!devOpt.has_value()) continue;
                chosen = cand;
                devId = *devOpt;
                chosenMeta = mm;
                break;
            }
            if (!chosenMeta) continue;

            PM_QUERY_ELEMENT elem{};
            elem.metric = chosen;
            elem.stat = intro.PickPolledStat(chosen);
            elem.deviceId = devId;
            elem.arrayIndex = 0;

            size_t idx = dynElems.size();
            dynElems.push_back(elem);
            dynSlots.push_back({sp.field, chosen, chosenMeta->polledType, chosenMeta->unit, idx});
        }

        if (dynElems.empty()) {
            return;
        }

        double windowMs = std::max(250.0, static_cast<double>(pollMs));
        PM_STATUS st = pmRegisterDynamicQuery(
            session,
            &dynQuery,
            dynElems.data(),
            static_cast<uint64_t>(dynElems.size()),
            windowMs,
            0.0);
        if (st != PM_STATUS_SUCCESS || !dynQuery) {
            dynQuery = nullptr;
            dynElems.clear();
            dynSlots.clear();
            return;
        }

        uint64_t maxEnd = 0;
        for (const auto& e : dynElems) {
            maxEnd = std::max(maxEnd, e.dataOffset + e.dataSize);
        }
        // Round up to 8-byte alignment
        dynBlobSize = static_cast<uint32_t>((maxEnd + 7ULL) & ~7ULL);
    }

    PM_STATUS PollTelemetry(uint32_t pid, TelemetrySnapshot& outSnap) {
        if (!dynQuery || dynBlobSize == 0) {
            return PM_STATUS_SUCCESS;
        }
        constexpr uint32_t kMaxSwapChains = 16;
        std::vector<uint8_t> buf(static_cast<size_t>(dynBlobSize) * kMaxSwapChains, 0);
        uint32_t numSwapChains = kMaxSwapChains;
        PM_STATUS st = pmPollDynamicQuery(dynQuery, pid, buf.data(), &numSwapChains);
        if (st != PM_STATUS_SUCCESS || numSwapChains == 0) {
            return st;
        }
        const uint8_t* blob = buf.data();
        outSnap.pollCount += 1;

        for (const auto& slot : dynSlots) {
            const auto& e = dynElems[slot.elemIndex];
            double raw = ReadNumericBlob(blob, e.dataOffset, slot.dataType);
            if (!std::isfinite(raw)) continue;
            switch (slot.field) {
                case DynField::GpuPower:
                    outSnap.gpuPowerW.Push(ConvertToWatts(raw, slot.unit), true);
                    break;
                case DynField::GpuUtilization:
                    outSnap.gpuLoadPct.Push(raw, true);
                    break;
                case DynField::GpuTemperature:
                    outSnap.gpuTempC.Push(raw, true);
                    break;
                case DynField::GpuFrequency:
                    outSnap.gpuClockMhz.Push(ConvertToMHz(raw, slot.unit), true);
                    break;
                case DynField::GpuMemUsed:
                    outSnap.vramBytes.Push(ConvertToBytes(raw, slot.unit), true);
                    break;
                case DynField::CpuUtilization:
                    outSnap.cpuLoadPct.Push(raw, true);
                    break;
                case DynField::CpuFrequency:
                    outSnap.cpuClockMhz.Push(ConvertToMHz(raw, slot.unit), true);
                    break;
                case DynField::CpuPower:
                    outSnap.cpuPowerW.Push(ConvertToWatts(raw, slot.unit), true);
                    break;
                case DynField::CpuTemperature:
                    outSnap.cpuTempC.Push(raw, true);
                    break;
            }
        }
        return PM_STATUS_SUCCESS;
    }

    const RegisteredFrameSlot* FindFrameSlot(FrameField f) const {
        auto it = frameSlotByField.find(static_cast<int>(f));
        return (it != frameSlotByField.end()) ? &frameSlots[it->second] : nullptr;
    }

    bool HasSwapChainField() const {
        return FindFrameSlot(FrameField::SwapChain) != nullptr;
    }

    uint64_t ReadFrameSwapChain(const uint8_t* blob) const {
        if (const auto* sl = FindFrameSlot(FrameField::SwapChain)) {
            return ReadUint64Blob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
        }
        return 0;
    }

    std::optional<double> ReadFrameTimeMs(const uint8_t* blob) const {
        if (const auto* sl = FindFrameSlot(FrameField::TimeInSeconds)) {
            double v = ReadNumericBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
            if (std::isfinite(v)) {
                return ConvertToSeconds(v, sl->unit) * 1000.0;
            }
        }
        return std::nullopt;
    }

    std::optional<double> ReadFrameBetweenPresentsMs(const uint8_t* blob) const {
        if (const auto* sl = FindFrameSlot(FrameField::MsBetweenPresents)) {
            double v = ReadNumericBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
            if (std::isfinite(v) && v > 0.0) {
                return ConvertToMilliseconds(v, sl->unit);
            }
        }
        return std::nullopt;
    }

    std::string FormatFrameRow(
        const uint8_t* blob,
        const std::string& appName,
        uint32_t pid,
        const TelemetrySnapshot& tele) const {
        auto getMs = [&](FrameField f) -> std::string {
            const auto* sl = FindFrameSlot(f);
            if (!sl) return "";
            double v = ReadNumericBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
            if (!std::isfinite(v)) return "";
            return FormatFixed(ConvertToMilliseconds(v, sl->unit), 4);
        };
        auto getInt = [&](FrameField f) -> std::string {
            const auto* sl = FindFrameSlot(f);
            if (!sl) return "";
            double v = ReadNumericBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
            if (!std::isfinite(v)) return "";
            return std::to_string(static_cast<int64_t>(std::llround(v)));
        };

        std::string swapHex;
        if (HasSwapChainField()) {
            swapHex = FormatSwapChainHex(ReadFrameSwapChain(blob));
        }

        std::string runtimeStr = "Unknown";
        if (const auto* sl = FindFrameSlot(FrameField::PresentRuntime)) {
            int32_t rt = ReadEnumBlob(blob, frameElems[sl->elemIndex].dataOffset);
            runtimeStr = RuntimeToLabel(rt);
        }

        std::string modeStr = "Unknown";
        if (const auto* sl = FindFrameSlot(FrameField::PresentMode)) {
            int32_t pm = ReadEnumBlob(blob, frameElems[sl->elemIndex].dataOffset);
            modeStr = PresentModeToLabel(pm);
        }

        std::string ftStr = "NotSet";
        if (const auto* sl = FindFrameSlot(FrameField::FrameType)) {
            int32_t ft = ReadEnumBlob(blob, frameElems[sl->elemIndex].dataOffset);
            ftStr = FrameTypeToLabel(ft);
        }

        std::string droppedStr = "0";
        if (const auto* sl = FindFrameSlot(FrameField::Dropped)) {
            droppedStr = ReadBoolBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType) ? "1" : "0";
        }

        std::string allowsTearingStr;
        if (const auto* sl = FindFrameSlot(FrameField::AllowsTearing)) {
            allowsTearingStr = ReadBoolBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType) ? "1" : "0";
        }

        std::string timeSecStr;
        if (const auto* sl = FindFrameSlot(FrameField::TimeInSeconds)) {
            double v = ReadNumericBlob(blob, frameElems[sl->elemIndex].dataOffset, sl->dataType);
            if (std::isfinite(v)) {
                timeSecStr = FormatFixed(ConvertToSeconds(v, sl->unit), 6);
            }
        }

        auto latestStr = [](const TelemetryStat& st, int prec) -> std::string {
            return (st.HasData() && std::isfinite(st.latest)) ? FormatFixed(st.latest, prec) : "";
        };

        std::ostringstream row;
        row << CsvEscape(appName) << ","
            << pid << ","
            << swapHex << ","
            << CsvEscape(runtimeStr) << ","
            << getInt(FrameField::SyncInterval) << ","
            << allowsTearingStr << ","
            << CsvEscape(modeStr) << ","
            << CsvEscape(ftStr) << ","
            << droppedStr << ","
            << timeSecStr << ","
            << getMs(FrameField::MsBetweenPresents) << ","
            << getMs(FrameField::MsInPresentAPI) << ","
            << getMs(FrameField::MsBetweenDisplayChange) << ","
            << getMs(FrameField::MsUntilDisplayed) << ","
            << getMs(FrameField::MsRenderPresentLatency) << ","
            << getMs(FrameField::MsGpuLatency) << ","
            << getMs(FrameField::MsGpuBusy) << ","
            << getMs(FrameField::MsGpuWait) << ","
            << getMs(FrameField::MsCpuBusy) << ","
            << getMs(FrameField::MsCpuWait) << ","
            << getMs(FrameField::MsClickToPhotonLatency) << ","
            << getMs(FrameField::MsAllInputToPhotonLatency) << ","
            << getMs(FrameField::MsPcLatency) << ","
            << getMs(FrameField::InstrumentedLatency) << ","
            << getMs(FrameField::MsAnimationError) << ","
            << getMs(FrameField::MsFlipDelay) << ","
            << getInt(FrameField::PsoCompileCount) << ","
            << getMs(FrameField::MsPsoCompileTime) << ","
            << latestStr(tele.gpuPowerW, 2) << ","
            << latestStr(tele.gpuLoadPct, 2) << ","
            << latestStr(tele.gpuTempC, 2) << ","
            << latestStr(tele.gpuClockMhz, 1) << ","
            << latestStr(tele.vramBytes, 0) << ","
            << latestStr(tele.cpuLoadPct, 2) << ","
            << latestStr(tele.cpuClockMhz, 1) << ","
            << latestStr(tele.cpuPowerW, 2) << ","
            << latestStr(tele.cpuTempC, 2);
        return row.str();
    }
};

constexpr const char* kCsvHeader =
    "Application,ProcessID,SwapChainAddress,PresentRuntime,SyncInterval,AllowsTearing,"
    "PresentMode,FrameType,Dropped,TimeInSeconds,"
    "MsBetweenPresents,MsInPresentAPI,MsBetweenDisplayChange,MsUntilDisplayed,"
    "MsRenderPresentLatency,MsGpuLatency,MsGpuBusy,MsGpuWait,MsCpuBusy,MsCpuWait,"
    "MsClickToPhotonLatency,MsAllInputToPhotonLatency,MsPcLatency,InstrumentedLatency,"
    "MsAnimationError,MsFlipDelay,PsoCompileCount,MsPsoCompileTime,"
    "GPUPower,GPUUtilization,GPUTemperature,GPUFrequency,GPUMemorySizeUsed,"
    "CPUUtilization,CPUFrequency,CPUPower,CPUTemperature";

// --- CLI Parsing ---

struct CliOptions {
    std::string processName;
    std::string outputCsvPath;
    std::string telemetryJsonPath;
    uint32_t pollMs = 250;
    uint32_t waitTimeoutSec = 0;
    bool requireFullscreen = false;
    bool waitForStart = false;
    double lockMinFps = 20.0;
    uint32_t lockWindowMs = 1000;
    uint32_t autoStopIdleMs = 0;
    bool showHelp = false;
    bool inspectOnly = false;
};

void PrintUsage() {
    std::fprintf(stderr,
        "presentmon-bridge - Intel PresentMon Service SDK CLI bridge for Latency Lab\n\n"
        "Usage:\n"
        "  presentmon-bridge.exe --process <exe_name> --output <path.csv> [options]\n\n"
        "Options:\n"
        "  --process <exe_name>           Required. Target process name (e.g. LosslessScaling.exe)\n"
        "  --output <path.csv>            Required. Output path for PresentMon-compatible frame CSV\n"
        "  --telemetry-output <path.json> Optional. Output path for telemetry summary JSON\n"
        "  --poll-ms <int>                Optional. Hardware telemetry poll interval in ms (default: 250)\n"
        "  --wait-timeout-sec <int>       Optional. Lock-on wait timeout in sec (default: 0 = infinite)\n"
        "  --require-fullscreen           Optional. Require a visible monitor-sized window before locking\n"
        "  --wait-for-start               Optional. Lock onto swapchain, then wait for stdin 'start' before recording CSV/telemetry\n"
        "  --lock-min-fps <float>         Optional. Min sustained FPS per swapchain to lock (default: 20.0, 0 = immediate)\n"
        "  --lock-window-ms <int>         Optional. Sliding window in ms for sustained lock gate (default: 1000)\n"
        "  --auto-stop-idle-ms <int>      Optional. Auto-stop if locked swapchain idles for N ms (default: 0 = disabled)\n"
        "  --inspect                      Print PresentMon SDK session, GPU, and registered metrics as JSON\n"
        "  -h, --help                     Show this help message and exit\n");
}

bool ParseCli(int argc, char** argv, CliOptions& opts, std::string& errOut) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto needVal = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                errOut = std::string("Missing value for ") + flag;
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            opts.showHelp = true;
            return true;
        } else if (arg == "--inspect") {
            opts.inspectOnly = true;
        } else if (arg == "--process") {
            const char* v = needVal("--process");
            if (!v) return false;
            opts.processName = v;
        } else if (arg == "--output") {
            const char* v = needVal("--output");
            if (!v) return false;
            opts.outputCsvPath = v;
        } else if (arg == "--telemetry-output") {
            const char* v = needVal("--telemetry-output");
            if (!v) return false;
            opts.telemetryJsonPath = v;
        } else if (arg == "--poll-ms") {
            const char* v = needVal("--poll-ms");
            if (!v) return false;
            int parsed = std::atoi(v);
            if (parsed <= 0) {
                errOut = "--poll-ms must be a positive integer";
                return false;
            }
            opts.pollMs = static_cast<uint32_t>(std::max<int>(PM_TELEMETRY_PERIOD_MIN, std::min<int>(PM_TELEMETRY_PERIOD_MAX, parsed)));
        } else if (arg == "--wait-timeout-sec") {
            const char* v = needVal("--wait-timeout-sec");
            if (!v) return false;
            int parsed = std::atoi(v);
            if (parsed < 0) {
                errOut = "--wait-timeout-sec must be >= 0";
                return false;
            }
            opts.waitTimeoutSec = static_cast<uint32_t>(parsed);
        } else if (arg == "--require-fullscreen") {
            opts.requireFullscreen = true;
        } else if (arg == "--wait-for-start") {
            opts.waitForStart = true;
        } else if (arg == "--lock-min-fps") {
            const char* v = needVal("--lock-min-fps");
            if (!v) return false;
            char* endPtr = nullptr;
            double parsed = std::strtod(v, &endPtr);
            if (endPtr == v || !std::isfinite(parsed) || parsed < 0.0) {
                errOut = "--lock-min-fps must be a non-negative number";
                return false;
            }
            opts.lockMinFps = parsed;
        } else if (arg == "--lock-window-ms") {
            const char* v = needVal("--lock-window-ms");
            if (!v) return false;
            int parsed = std::atoi(v);
            if (parsed <= 0) {
                errOut = "--lock-window-ms must be a positive integer";
                return false;
            }
            opts.lockWindowMs = static_cast<uint32_t>(parsed);
        } else if (arg == "--auto-stop-idle-ms") {
            const char* v = needVal("--auto-stop-idle-ms");
            if (!v) return false;
            int parsed = std::atoi(v);
            if (parsed < 0) {
                errOut = "--auto-stop-idle-ms must be >= 0";
                return false;
            }
            opts.autoStopIdleMs = static_cast<uint32_t>(parsed);
        } else {
            errOut = "Unknown argument: " + arg;
            return false;
        }
    }

    if (opts.inspectOnly) {
        return true;
    }
    if (opts.processName.empty()) {
        errOut = "Missing required argument: --process <exe_name>";
        return false;
    }
    if (opts.outputCsvPath.empty()) {
        errOut = "Missing required argument: --output <path.csv>";
        return false;
    }
    return true;
}

bool WriteTelemetrySummaryFile(
    const std::string& path,
    const CliOptions& opts,
    const BridgeSession& bridge,
    uint32_t lockedPid,
    const std::string& lockedExe,
    uint64_t totalFrames,
    StopReason stopReason,
    const TelemetrySnapshot& tele) {
    namespace fs = std::filesystem;
    try {
        fs::path p(path);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path());
        }
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs << "{\n"
            << "  \"process\": \"" << JsonEscape(lockedExe.empty() ? opts.processName : lockedExe) << "\",\n"
            << "  \"pid\": " << lockedPid << ",\n"
            << "  \"frames\": " << totalFrames << ",\n"
            << "  \"stop_reason\": \"" << StopReasonToString(stopReason) << "\",\n"
            << "  \"output_csv\": \"" << JsonEscape(opts.outputCsvPath) << "\",\n"
            << "  \"api_version\": \"" << JsonEscape(bridge.apiVersionStr) << "\",\n"
            << "  \"gpu_name\": \"" << JsonEscape(bridge.intro.selectedGpuName) << "\",\n"
            << "  \"gpu_vendor\": \"" << JsonEscape(bridge.intro.selectedGpuVendor) << "\",\n"
            << "  \"poll_ms\": " << opts.pollMs << ",\n"
            << "  \"telemetry_summary\": " << tele.SummaryJson() << "\n"
            << "}\n";
        ofs.flush();
        return ofs.good();
    } catch (...) {
        return false;
    }
}

}  // namespace

int main(int argc, char** argv) {
    // Unbuffered stdout for immediate JSON-line delivery to parent processes
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    EnablePerMonitorDpiAwareness();

    CliOptions opts;
    std::string cliErr;
    if (!ParseCli(argc, argv, opts, cliErr)) {
        EmitError("BAD_ARGUMENT", cliErr);
        PrintUsage();
        return 2;
    }
    if (opts.showHelp) {
        PrintUsage();
        return 0;
    }

    if (opts.inspectOnly) {
        BridgeSession bridge;
        std::string errCode, errMsg;
        if (!bridge.OpenAndRegister(opts.pollMs, errCode, errMsg)) {
            EmitError(errCode, errMsg);
            return 1;
        }
        TelemetrySnapshot snap;
        uint32_t selfPid = static_cast<uint32_t>(GetCurrentProcessId());
        pmStartTrackingProcess(bridge.session, selfPid);
        Sleep(static_cast<DWORD>(std::max<uint32_t>(300, opts.pollMs)));
        PM_STATUS pollSt = bridge.PollTelemetry(selfPid, snap);
        pmStopTrackingProcess(bridge.session, selfPid);

        std::ostringstream oss;
        oss << "{\"event\":\"inspect\",\"api_version\":\"" << JsonEscape(bridge.apiVersionStr)
            << "\",\"gpu_id\":" << bridge.intro.selectedGpuId
            << ",\"gpu\":\"" << JsonEscape(bridge.intro.selectedGpuName)
            << "\",\"gpu_vendor\":\"" << JsonEscape(bridge.intro.selectedGpuVendor)
            << "\",\"frame_metrics_count\":" << bridge.frameSlots.size()
            << ",\"frame_blob_size\":" << bridge.frameBlobSize
            << ",\"dynamic_metrics_count\":" << bridge.dynSlots.size()
            << ",\"dynamic_blob_size\":" << bridge.dynBlobSize
            << ",\"poll_status\":\"" << PmStatusToString(pollSt)
            << "\",\"telemetry_summary\":" << snap.SummaryJson() << "}";
        EmitJsonLine(oss.str());
        bridge.Close();
        return 0;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    // Ensure CSV output parent directory exists and open CSV cleanly before starting session
    std::ofstream csvOut;
    try {
        std::filesystem::path outPath(opts.outputCsvPath);
        if (outPath.has_parent_path()) {
            std::filesystem::create_directories(outPath.parent_path());
        }
        csvOut.open(outPath, std::ios::binary | std::ios::trunc);
        if (!csvOut) {
            EmitError("IO_ERROR", "Unable to open CSV output file: " + opts.outputCsvPath);
            return 3;
        }
        csvOut << kCsvHeader << "\n";
        csvOut.flush();
    } catch (const std::exception& ex) {
        EmitError("IO_ERROR", std::string("Failed preparing CSV output path: ") + ex.what());
        return 3;
    }

    BridgeSession bridge;
    std::string errCode, errMsg;
    if (!bridge.OpenAndRegister(opts.pollMs, errCode, errMsg)) {
        EmitError(errCode, errMsg);
        csvOut.close();
        return 1;
    }

    {
        std::ostringstream oss;
        oss << "{\"event\":\"session_open\",\"api_version\":\"" << JsonEscape(bridge.apiVersionStr)
            << "\",\"gpu\":\"" << JsonEscape(bridge.intro.selectedGpuName)
            << "\",\"gpu_vendor\":\"" << JsonEscape(bridge.intro.selectedGpuVendor) << "\"}";
        EmitJsonLine(oss.str());
    }

    // Start background stdin listener for "stop"
    std::thread stdinThread(StdinReaderWorker);
    stdinThread.detach();

    enum class State {
        WaitingForProcess,
        WaitingForFrames,
        Locked,
    };

    State state = State::WaitingForProcess;
    bool isRecording = !opts.waitForStart;
    bool emittedWaitingForProcess = false;
    std::map<uint32_t, std::string> trackedCandidates;
    std::map<std::pair<uint32_t, uint64_t>, SwapChainGateState> lockTrackers;
    uint32_t lockedPid = 0;
    std::string lockedExe = opts.processName;
    std::optional<uint64_t> lockedSwapChain;
    uint64_t totalFrames = 0;
    TelemetrySnapshot telemetry;

    constexpr double kMaxLockGapMs = 200.0;
    const size_t requiredLockFrames = (opts.lockMinFps <= 0.0)
        ? 1u
        : std::max<size_t>(1u, static_cast<size_t>(std::ceil(
            opts.lockMinFps * static_cast<double>(opts.lockWindowMs) / 1000.0)));
    const double lockWindowMsD = static_cast<double>(opts.lockWindowMs);

    constexpr uint32_t kFrameBatchCap = 512;
    std::vector<uint8_t> frameBuffer(static_cast<size_t>(bridge.frameBlobSize) * kFrameBatchCap, 0);

    auto startTime = Clock::now();
    auto lastProcScan = Clock::time_point{};
    auto lastTelePoll = Clock::time_point{};
    auto lastHeartbeat = Clock::now();
    auto lastLockedFrameTime = Clock::now();
    auto lastFsCheck = Clock::time_point{};
    std::optional<Clock::time_point> fullscreenLostSince;
    uint64_t framesSinceLastTelePoll = 0;

    auto clearTrackersForPid = [&](uint32_t pid) {
        for (auto it = lockTrackers.begin(); it != lockTrackers.end();) {
            if (it->first.first == pid) {
                it = lockTrackers.erase(it);
            } else {
                ++it;
            }
        }
    };

    auto stopAllTracked = [&]() {
        if (!bridge.session) return;
        for (const auto& kv : trackedCandidates) {
            pmStopTrackingProcess(bridge.session, kv.first);
        }
        trackedCandidates.clear();
        lockTrackers.clear();
        if (lockedPid != 0) {
            pmStopTrackingProcess(bridge.session, lockedPid);
        }
    };

    auto tryReopenSession = [&](PM_STATUS triggerStatus) -> bool {
        EmitError(PmStatusToString(triggerStatus), "PresentMon session interrupted; attempting to reopen.");
        trackedCandidates.clear();
        lockTrackers.clear();
        std::string rc, rm;
        if (!bridge.OpenAndRegister(opts.pollMs, rc, rm)) {
            EmitError(rc, rm);
            return false;
        }
        frameBuffer.assign(static_cast<size_t>(bridge.frameBlobSize) * kFrameBatchCap, 0);
        if (state == State::Locked && lockedPid != 0) {
            PM_STATUS ts = pmStartTrackingProcess(bridge.session, lockedPid);
            if (ts != PM_STATUS_SUCCESS && ts != PM_STATUS_ALREADY_TRACKING_PROCESS) {
                lockedPid = 0;
                lockedSwapChain.reset();
                state = State::WaitingForProcess;
                emittedWaitingForProcess = false;
            }
        } else {
            lockedSwapChain.reset();
            state = State::WaitingForProcess;
            emittedWaitingForProcess = false;
        }
        return true;
    };

    auto drainFramesForPid = [&](
        uint32_t pid,
        const std::string& exeName,
        bool writeCsv,
        std::optional<uint64_t> filterSwapChain = std::nullopt) -> std::pair<uint64_t, PM_STATUS> {
        uint64_t written = 0;
        const bool canFilterSc = filterSwapChain.has_value() && bridge.HasSwapChainField();
        while (true) {
            uint32_t count = kFrameBatchCap;
            PM_STATUS st = pmConsumeFrames(bridge.frameQuery, pid, frameBuffer.data(), &count);
            if (st != PM_STATUS_SUCCESS) {
                return {written, st};
            }
            if (count == 0) {
                return {written, PM_STATUS_SUCCESS};
            }
            if (writeCsv) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint8_t* blob = frameBuffer.data() + static_cast<size_t>(i) * bridge.frameBlobSize;
                    if (canFilterSc && bridge.ReadFrameSwapChain(blob) != *filterSwapChain) {
                        continue;
                    }
                    csvOut << bridge.FormatFrameRow(blob, exeName, pid, telemetry) << "\n";
                    ++written;
                }
            }
            if (count < kFrameBatchCap) {
                return {written, PM_STATUS_SUCCESS};
            }
        }
    };

    int exitCode = 0;

    while (!g_stopRequested.load()) {
        auto now = Clock::now();

        // Check wait-timeout only before first lock-on
        if (opts.waitTimeoutSec > 0 && state != State::Locked && totalFrames == 0) {
            auto elapsedSec = std::chrono::duration_cast<std::chrono::seconds>(now - startTime).count();
            if (elapsedSec >= static_cast<long long>(opts.waitTimeoutSec)) {
                EmitError("WAIT_TIMEOUT", "Timed out waiting for presenting frames from " + opts.processName);
                exitCode = 4;
                break;
            }
        }

        if (state == State::WaitingForProcess || state == State::WaitingForFrames) {
            if (now - lastProcScan >= std::chrono::milliseconds(150)) {
                lastProcScan = now;
                auto found = FindProcessesByName(opts.processName);
                std::set<uint32_t> aliveSet;
                for (const auto& c : found) {
                    aliveSet.insert(c.pid);
                }

                // Prune exited candidate PIDs
                for (auto it = trackedCandidates.begin(); it != trackedCandidates.end();) {
                    if (aliveSet.find(it->first) == aliveSet.end()) {
                        pmStopTrackingProcess(bridge.session, it->first);
                        clearTrackersForPid(it->first);
                        it = trackedCandidates.erase(it);
                    } else {
                        ++it;
                    }
                }

                // Start tracking any newly discovered matching PIDs
                bool wasWaitingForFrames = (state == State::WaitingForFrames);
                uint32_t firstNewPid = 0;
                std::string firstNewExe;
                for (const auto& c : found) {
                    if (trackedCandidates.find(c.pid) != trackedCandidates.end()) continue;
                    PM_STATUS st = pmStartTrackingProcess(bridge.session, c.pid);
                    if (st == PM_STATUS_SESSION_NOT_OPEN || st == PM_STATUS_PIPE_ERROR) {
                        if (!tryReopenSession(st)) {
                            exitCode = 1;
                            g_stopRequested.store(true);
                        }
                        break;
                    }
                    if (st == PM_STATUS_SUCCESS || st == PM_STATUS_ALREADY_TRACKING_PROCESS) {
                        trackedCandidates[c.pid] = c.exeName;
                        if (firstNewPid == 0) {
                            firstNewPid = c.pid;
                            firstNewExe = c.exeName;
                        }
                    }
                }
                if (!trackedCandidates.empty() && (!wasWaitingForFrames || firstNewPid != 0)) {
                    state = State::WaitingForFrames;
                    emittedWaitingForProcess = false;
                    if (!wasWaitingForFrames) {
                        uint32_t reportPid = firstNewPid != 0 ? firstNewPid : trackedCandidates.begin()->first;
                        const std::string& reportExe = firstNewPid != 0 ? firstNewExe : trackedCandidates.begin()->second;
                        std::ostringstream oss;
                        oss << "{\"event\":\"waiting_for_frames\",\"process\":\"" << JsonEscape(reportExe)
                            << "\",\"pid\":" << reportPid << "}";
                        EmitJsonLine(oss.str());
                    }
                }

                if (trackedCandidates.empty()) {
                    state = State::WaitingForProcess;
                    if (!emittedWaitingForProcess) {
                        emittedWaitingForProcess = true;
                        std::ostringstream oss;
                        oss << "{\"event\":\"waiting_for_process\",\"process\":\"" << JsonEscape(opts.processName) << "\"}";
                        EmitJsonLine(oss.str());
                    }
                }
            }

            // Poll frames across tracked candidates; discard all pre-lock frames and evaluate
            // fullscreen + sustained-FPS per-swapchain lock gating before entering Locked.
            if (state == State::WaitingForFrames && !g_stopRequested.load()) {
                for (const auto& kv : trackedCandidates) {
                    uint32_t candPid = kv.first;
                    const std::string& candExe = kv.second;

                    std::optional<WindowRectSize> fsWin;
                    if (opts.requireFullscreen) {
                        fsWin = FindFullscreenWindowForPid(candPid);
                        if (!fsWin.has_value()) {
                            // Drain and discard UI/tooltip frames so ring buffer stays fresh,
                            // without advancing the lock gate until fullscreen window exists.
                            clearTrackersForPid(candPid);
                            auto [_, dst] = drainFramesForPid(candPid, candExe, false);
                            if (dst == PM_STATUS_SESSION_NOT_OPEN || dst == PM_STATUS_PIPE_ERROR) {
                                if (!tryReopenSession(dst)) {
                                    exitCode = 1;
                                    g_stopRequested.store(true);
                                }
                                break;
                            }
                            continue;
                        }
                    }

                    bool didLock = false;
                    uint64_t matchedSwapChain = 0;
                    double matchedLockFps = 0.0;
                    PM_STATUS consumeSt = PM_STATUS_SUCCESS;

                    while (!didLock) {
                        uint32_t count = kFrameBatchCap;
                        consumeSt = pmConsumeFrames(bridge.frameQuery, candPid, frameBuffer.data(), &count);
                        if (consumeSt != PM_STATUS_SUCCESS || count == 0) {
                            break;
                        }
                        double fallbackNowMs = std::chrono::duration<double, std::milli>(Clock::now() - startTime).count();
                        for (uint32_t i = 0; i < count; ++i) {
                            const uint8_t* blob = frameBuffer.data() + static_cast<size_t>(i) * bridge.frameBlobSize;
                            uint64_t scAddr = bridge.ReadFrameSwapChain(blob);
                            double tsMs = bridge.ReadFrameTimeMs(blob).value_or(fallbackNowMs + static_cast<double>(i) * 0.001);
                            auto& gate = lockTrackers[{candPid, scAddr}];
                            double lockFps = 0.0;
                            if (gate.PushAndCheck(
                                    tsMs,
                                    lockWindowMsD,
                                    requiredLockFrames,
                                    kMaxLockGapMs,
                                    lockFps,
                                    bridge.ReadFrameBetweenPresentsMs(blob))) {
                                didLock = true;
                                matchedSwapChain = scAddr;
                                matchedLockFps = lockFps;
                                isRecording = (!opts.waitForStart) || g_startRequested.load();
                                if (isRecording) {
                                    // Seed telemetry cleanly on lock, then write any remaining post-lock
                                    // frames in this batch belonging to the locked swapchain.
                                    bridge.PollTelemetry(candPid, telemetry);
                                    lastTelePoll = Clock::now();
                                    const bool canFilterSc = bridge.HasSwapChainField();
                                    for (uint32_t j = i + 1; j < count; ++j) {
                                        const uint8_t* remBlob = frameBuffer.data() + static_cast<size_t>(j) * bridge.frameBlobSize;
                                        if (canFilterSc && bridge.ReadFrameSwapChain(remBlob) != matchedSwapChain) {
                                            continue;
                                        }
                                        csvOut << bridge.FormatFrameRow(remBlob, candExe, candPid, telemetry) << "\n";
                                        ++totalFrames;
                                    }
                                }
                                break;
                            }
                        }
                        if (count < kFrameBatchCap) {
                            break;
                        }
                    }

                    if (consumeSt == PM_STATUS_SESSION_NOT_OPEN || consumeSt == PM_STATUS_PIPE_ERROR) {
                        if (!tryReopenSession(consumeSt)) {
                            exitCode = 1;
                            g_stopRequested.store(true);
                        }
                        break;
                    }

                    if (didLock) {
                        lockedPid = candPid;
                        lockedExe = candExe;
                        lockedSwapChain = matchedSwapChain;
                        // Stop tracking non-presenting sibling candidates
                        for (const auto& other : trackedCandidates) {
                            if (other.first != lockedPid) {
                                pmStopTrackingProcess(bridge.session, other.first);
                            }
                        }
                        trackedCandidates.clear();
                        lockTrackers.clear();
                        state = State::Locked;
                        auto lockNow = Clock::now();
                        lastHeartbeat = lockNow;
                        lastLockedFrameTime = lockNow;
                        lastFsCheck = lockNow;
                        fullscreenLostSince.reset();
                        framesSinceLastTelePoll = 0;
                        csvOut.flush();

                        std::ostringstream oss;
                        oss << "{\"event\":\"locked\",\"process\":\"" << JsonEscape(lockedExe)
                            << "\",\"pid\":" << lockedPid
                            << ",\"frames\":" << totalFrames
                            << ",\"swapchain\":\"" << FormatSwapChainHex(matchedSwapChain) << "\""
                            << ",\"lock_fps\":" << FormatFixed(matchedLockFps, 1);
                        if (fsWin.has_value()) {
                            oss << ",\"fullscreen_window\":{\"w\":" << fsWin->width
                                << ",\"h\":" << fsWin->height << "}";
                        }
                        oss << "}";
                        EmitJsonLine(oss.str());
                        if (isRecording && opts.waitForStart) {
                            std::ostringstream rss;
                            rss << "{\"event\":\"recording_started\",\"process\":\"" << JsonEscape(lockedExe)
                                << "\",\"pid\":" << lockedPid
                                << ",\"swapchain\":\"" << FormatSwapChainHex(matchedSwapChain) << "\"}";
                            EmitJsonLine(rss.str());
                        }
                        break;
                    }
                }
            }
        } else if (state == State::Locked) {
            if (!isRecording) {
                // Locked standby (--wait-for-start): drain and discard frames until stdin "start" arrives
                if (g_startRequested.load()) {
                    // Discard any queued pre-start frames right before starting the clean recording window
                    auto [_, flushSt] = drainFramesForPid(lockedPid, lockedExe, false);
                    if (flushSt == PM_STATUS_SESSION_NOT_OPEN || flushSt == PM_STATUS_PIPE_ERROR) {
                        if (!tryReopenSession(flushSt)) {
                            exitCode = 1;
                            break;
                        }
                        continue;
                    }
                    isRecording = true;
                    lastLockedFrameTime = now;
                    lastFsCheck = now;
                    lastHeartbeat = now;
                    fullscreenLostSince.reset();
                    framesSinceLastTelePoll = 0;
                    bridge.PollTelemetry(lockedPid, telemetry);
                    lastTelePoll = now;

                    std::ostringstream rss;
                    rss << "{\"event\":\"recording_started\",\"process\":\"" << JsonEscape(lockedExe)
                        << "\",\"pid\":" << lockedPid
                        << ",\"swapchain\":\"" << FormatSwapChainHex(lockedSwapChain.value_or(0)) << "\"}";
                    EmitJsonLine(rss.str());
                } else {
                    auto [_, st] = drainFramesForPid(lockedPid, lockedExe, false);
                    if (st == PM_STATUS_SESSION_NOT_OPEN || st == PM_STATUS_PIPE_ERROR) {
                        if (!tryReopenSession(st)) {
                            exitCode = 1;
                            break;
                        }
                        continue;
                    }
                    // If target exited or fullscreen disappeared during standby, drop back cleanly to re-lock
                    if (now - lastProcScan >= std::chrono::milliseconds(250)) {
                        lastProcScan = now;
                        bool lostTarget = !IsPidAlive(lockedPid) ||
                            (opts.requireFullscreen && !FindFullscreenWindowForPid(lockedPid).has_value());
                        if (lostTarget) {
                            pmStopTrackingProcess(bridge.session, lockedPid);
                            lockedPid = 0;
                            lockedSwapChain.reset();
                            lockTrackers.clear();
                            state = State::WaitingForProcess;
                            emittedWaitingForProcess = false;
                            continue;
                        }
                    }
                    Sleep(16);
                    continue;
                }
            }

            auto [nFrames, st] = drainFramesForPid(lockedPid, lockedExe, true, lockedSwapChain);
            if (st == PM_STATUS_SESSION_NOT_OPEN || st == PM_STATUS_PIPE_ERROR) {
                if (!tryReopenSession(st)) {
                    exitCode = 1;
                    break;
                }
            } else if (nFrames > 0) {
                totalFrames += nFrames;
                framesSinceLastTelePoll += nFrames;
                lastLockedFrameTime = now;
            }

            // Only accumulate telemetry polls into telemetry_summary when at least one new
            // locked-swapchain frame arrived since the previous poll (prevents idle-tail dilution).
            if (now - lastTelePoll >= std::chrono::milliseconds(opts.pollMs)) {
                lastTelePoll = now;
                if (framesSinceLastTelePoll > 0) {
                    PM_STATUS pst = bridge.PollTelemetry(lockedPid, telemetry);
                    framesSinceLastTelePoll = 0;
                    if (pst == PM_STATUS_SESSION_NOT_OPEN || pst == PM_STATUS_PIPE_ERROR) {
                        if (!tryReopenSession(pst)) {
                            exitCode = 1;
                            break;
                        }
                    }
                }
            }

            // Auto-stop failsafe when enabled (--auto-stop-idle-ms > 0)
            if (opts.autoStopIdleMs > 0) {
                if (now - lastLockedFrameTime >= std::chrono::milliseconds(opts.autoStopIdleMs)) {
                    RequestStop(StopReason::IdleTimeout);
                    break;
                }
                if (opts.requireFullscreen && (now - lastFsCheck >= std::chrono::milliseconds(150))) {
                    lastFsCheck = now;
                    if (FindFullscreenWindowForPid(lockedPid).has_value()) {
                        fullscreenLostSince.reset();
                    } else {
                        if (!fullscreenLostSince.has_value()) {
                            fullscreenLostSince = now;
                        } else if (now - *fullscreenLostSince >= std::chrono::milliseconds(1000)) {
                            RequestStop(StopReason::FullscreenLost);
                            break;
                        }
                    }
                }
            }

            // Detect process exit while recording
            if (now - lastProcScan >= std::chrono::milliseconds(250)) {
                lastProcScan = now;
                if (!IsPidAlive(lockedPid)) {
                    pmFlushFrames(bridge.session, lockedPid);
                    auto [remFrames, _] = drainFramesForPid(lockedPid, lockedExe, true, lockedSwapChain);
                    totalFrames += remFrames;
                    csvOut.flush();
                    pmStopTrackingProcess(bridge.session, lockedPid);
                    lockedPid = 0;
                    lockedSwapChain.reset();
                    lockTrackers.clear();
                    fullscreenLostSince.reset();
                    framesSinceLastTelePoll = 0;
                    if (opts.autoStopIdleMs > 0) {
                        RequestStop(opts.requireFullscreen ? StopReason::FullscreenLost : StopReason::IdleTimeout);
                        break;
                    }
                    state = State::WaitingForProcess;
                    emittedWaitingForProcess = false;
                    continue;
                }
            }

            // Periodic ~1s heartbeat while recording
            if (now - lastHeartbeat >= std::chrono::seconds(1)) {
                lastHeartbeat = now;
                csvOut.flush();
                std::ostringstream oss;
                oss << "{\"event\":\"recording\",\"frames\":" << totalFrames;
                if (telemetry.gpuPowerW.HasData()) {
                    oss << ",\"gpu_power_w\":" << FormatFixed(telemetry.gpuPowerW.latest, 1);
                }
                if (telemetry.gpuLoadPct.HasData()) {
                    oss << ",\"gpu_load_pct\":" << FormatFixed(telemetry.gpuLoadPct.latest, 1);
                }
                if (telemetry.gpuTempC.HasData()) {
                    oss << ",\"gpu_temp_c\":" << FormatFixed(telemetry.gpuTempC.latest, 1);
                }
                if (telemetry.vramBytes.HasData()) {
                    oss << ",\"vram_used_mb\":" << FormatFixed(telemetry.vramBytes.latest / (1024.0 * 1024.0), 1);
                }
                if (telemetry.cpuLoadPct.HasData()) {
                    oss << ",\"cpu_load_pct\":" << FormatFixed(telemetry.cpuLoadPct.latest, 1);
                }
                oss << "}";
                EmitJsonLine(oss.str());
            }
        }

        Sleep(16);
    }

    // Final flush on stop
    StopReason finalStopReason = static_cast<StopReason>(g_stopReason.load());
    if (finalStopReason == StopReason::None) {
        finalStopReason = StopReason::Stdin;
    }

    if (bridge.session && lockedPid != 0 && isRecording) {
        pmFlushFrames(bridge.session, lockedPid);
        auto [finalFrames, _] = drainFramesForPid(lockedPid, lockedExe, true, lockedSwapChain);
        totalFrames += finalFrames;
        framesSinceLastTelePoll += finalFrames;
        if (framesSinceLastTelePoll > 0) {
            bridge.PollTelemetry(lockedPid, telemetry);
            framesSinceLastTelePoll = 0;
        }
    }
    stopAllTracked();

    csvOut.flush();
    csvOut.close();

    if (!opts.telemetryJsonPath.empty()) {
        if (!WriteTelemetrySummaryFile(opts.telemetryJsonPath, opts, bridge, lockedPid, lockedExe, totalFrames, finalStopReason, telemetry)) {
            EmitError("IO_ERROR", "Failed to write telemetry summary JSON: " + opts.telemetryJsonPath);
        }
    }

    bridge.Close();

    if (exitCode == 0) {
        std::ostringstream oss;
        oss << "{\"event\":\"stopped\",\"stop_reason\":\"" << StopReasonToString(finalStopReason)
            << "\",\"frames\":" << totalFrames
            << ",\"output\":\"" << JsonEscape(opts.outputCsvPath)
            << "\",\"telemetry_summary\":" << telemetry.SummaryJson() << "}";
        EmitJsonLine(oss.str());
    }
    return exitCode;
}
