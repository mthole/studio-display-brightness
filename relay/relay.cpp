// sdb-relay - writes the brightness Windows asks for to an Apple Studio Display.
//
// The SbppMonFilter driver makes Windows treat the display like a laptop panel: the Settings
// and Quick Settings sliders, automatic brightness and the WMI brightness API (Logi Options+
// among its callers) all end as a "set this level" in the driver. The driver has no USB code;
// it hands each level to one user-mode client over \\.\SbppBridge (include/sbpp_bridge.h).
// This program is that client and nothing more:
//
//   1. it writes each requested level to the panel, a single HID feature value;
//   2. it reports the level back, so what Windows reads stays true;
//   3. it applies the requests Windows' Display Enhancement Service drops (see PlanWatch).
//
// It never decides a level itself. Windows owns brightness; this is the last hop.
//
//   sdb-relay            run in the background, with a notification-area (tray) icon: it shows
//                        that the relay is running and connected, and has a brightness slider,
//                        Restart and Quit
//   sdb-relay run --raw  the same, without the plan watch: only what the driver relays is
//                        written. Plan changes Windows never acts on are logged, not applied.
//   sdb-relay run --no-tray  run with no icon at all
//   sdb-relay status [--json]  read the relay heartbeat and driver snapshot
//   sdb-relay set <pct>  write a level straight to the panel (diagnostics; Windows is not told)
//   sdb-relay stop [--wait [seconds]]  ask the running relay to exit
//   sdb-relay version    print the relay version, protocol and build commit

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <sddl.h>
#include <hidclass.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <windowsx.h>
extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#include "sbpp_bridge.h"
#include "logic.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
// Common Controls 6, so the tray slider is drawn in the current Windows style.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

using logic::number;

static_assert(sizeof(SBPP_REQUEST) == 16);
static_assert(sizeof(SBPP_REPORT) == 16);

#ifndef SDB_COMMIT
#define SDB_COMMIT unknown
#endif
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)

class Handle {
  public:
	explicit Handle(HANDLE h = nullptr) : h_(h) {}
	Handle(const Handle &) = delete;
	Handle &operator=(const Handle &) = delete;
	~Handle() {
		DWORD err = GetLastError();
		reset();
		SetLastError(err);
	}
	HANDLE get() const { return h_; }
	explicit operator bool() const { return h_ && h_ != INVALID_HANDLE_VALUE; }
	void reset(HANDLE h = nullptr) {
		if (*this) CloseHandle(h_);
		h_ = h;
	}

  private:
	HANDLE h_;
};

HANDLE g_stop = nullptr;   // manual reset, also interrupts pending I/O

// The one display the driver bridges today: Studio Display (2022), USB 05AC:1114.
constexpr wchar_t kDisplayUsbId[] = L"vid_05ac&pid_1114";
// HID Monitor page, Brightness: one 32-bit feature value, hundredths of a nit.
constexpr USAGE kPageMonitor     = 0x0082;
constexpr USAGE kUsageBrightness = 0x0010;

/* ---------------------------------------------------------------- logging */

Handle g_log;
std::mutex g_logLock;
HANDLE g_out = nullptr;   // stdout when a command was run from a shell

void writeUtf8(HANDLE h, const std::wstring &s) {
	if (!h || h == INVALID_HANDLE_VALUE) return;
	int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
	std::string u((size_t)n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), u.data(), n, nullptr, nullptr);
	DWORD wrote = 0;
	WriteFile(h, u.data(), (DWORD)u.size(), &wrote, nullptr);
}

std::wstring format(const wchar_t *fmt, va_list ap) {
	wchar_t buf[1024];
	_vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
	return buf;
}

void logLine(const wchar_t *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	std::wstring msg = format(fmt, ap);
	va_end(ap);
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t stamp[40];
	swprintf_s(stamp, L"%04u-%02u-%02u %02u:%02u:%02u.%03u  ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
	           t.wSecond, t.wMilliseconds);
	std::wstring line = std::wstring(stamp) + msg + L"\r\n";
	std::lock_guard lock(g_logLock);
	writeUtf8(g_log.get(), line);
	writeUtf8(g_out, line);
}

void print(const wchar_t *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	std::wstring msg = format(fmt, ap) + L"\r\n";
	va_end(ap);
	writeUtf8(g_out, msg);
}

std::wstring dataDir() {
	PWSTR base = nullptr;
	std::wstring dir;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) return {};
	dir = base;
	CoTaskMemFree(base);
	return dir + L"\\StudioDisplayBrightness";
}

std::wstring logPath() {
	std::wstring dir = dataDir();
	if (dir.empty()) return {};
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir + L"\\relay.log";
}

void openLog() {
	std::lock_guard lock(g_logLock);
	std::wstring path = logPath();
	WIN32_FILE_ATTRIBUTE_DATA info{};
	if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) &&
	    (info.nFileSizeHigh || info.nFileSizeLow > 1024 * 1024)) {
		g_log.reset();
		std::wstring old = path + L".old";
		MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
	}
	if (g_log) return;
	g_log.reset(CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!g_log) {
		DWORD error = GetLastError();
		std::wstring msg = L"sdb-relay: cannot open log " + path + L" (" + std::to_wstring(error) + L")\n";
		OutputDebugStringW(msg.c_str());
	}
}

std::wstring fmt(const wchar_t *f, ...) {
	va_list ap;
	va_start(ap, f);
	std::wstring s = format(f, ap);
	va_end(ap);
	return s;
}

/* ------------------------------------------------------- what the tray shows */

// The relay loop runs on its own thread; the tray icon lives on the main thread and is told
// to redraw whenever one of these changes.
enum class Link : long { Starting, NoPanel, NoDriver, Connected };

constexpr UINT kMsgState = WM_APP + 1;   // the link or the level changed
constexpr UINT kMsgTray  = WM_APP + 2;   // the notification-area icon's callback

std::atomic<long> g_link{(long)Link::Starting};
std::atomic<int>  g_level{-1};           // the panel's level as the relay last wrote or read it
std::atomic<HWND> g_tray{nullptr};       // the tray's hidden window, while there is one

void notifyTray() {
	HWND h = g_tray.load();
	if (h) PostMessageW(h, kMsgState, 0, 0);
}
void setLink(Link l) {
	if (g_link.exchange((long)l) != (long)l) notifyTray();
}
void setLevel(int pct) {
	if (g_level.exchange(pct) != pct) notifyTray();
}

// One writer, one small temporary record beside the log. A global page-file mapping
// would require SeCreateGlobalPrivilege. Readers never open the panel or the bridge.
struct Snapshot {
	ULONGLONG tick, read, io;
	DWORD sessionId, error, protocol;
	Link link;
	int level;
	DWORD tray;
};
Handle g_snapshot;
DWORD g_sessionId = 0;
ULONGLONG g_lastRead = 0;   // worker only
std::atomic<ULONGLONG> g_lastIo{0};
std::atomic<DWORD> g_lastError{0};
constexpr ULONGLONG kFreshMs = 15000;

std::wstring snapshotPath(bool local) {
	std::wstring dir = dataDir();
	if (dir.empty()) return {};
	return dir + (local ? fmt(L"\\relay-%lu.state", g_sessionId) : L"\\relay.state");
}

void publish(DWORD error = 0) {
	// Heartbeats continue in headless mode and while waiting for hardware.
	static ULONGLONG nextCheck = GetTickCount64() + 3600000;
	if (GetTickCount64() >= nextCheck) {
		openLog();
		nextCheck = GetTickCount64() + 3600000;
	}
	if (error) g_lastError = error;
	if (!g_snapshot) return;
	Snapshot state{GetTickCount64(), g_lastRead, g_lastIo.load(), g_sessionId, error, SBPP_BRIDGE_VERSION,
	               (Link)g_link.load(), g_level.load(), g_tray.load() ? 1UL : 0UL};
	DWORD wrote = 0;
	SetFilePointer(g_snapshot.get(), 0, nullptr, FILE_BEGIN);
	if (!WriteFile(g_snapshot.get(), &state, sizeof(state), &wrote, nullptr) || wrote != sizeof(state))
		logLine(L"writing the relay status failed (%lu)", GetLastError());
}

/* ------------------------------------------------------------------ panel */

// Keep the caller's buffers and OVERLAPPED alive until the driver completes cancellation.
// A broken driver must never cause a return into code that reuses outstanding buffers.
void cancelAndDrain(HANDLE dev, OVERLAPPED &ov) {
	CancelIoEx(dev, &ov);
	if (WaitForSingleObject(ov.hEvent, 3000) != WAIT_OBJECT_0) {
		logLine(L"I/O did not complete after cancellation; terminating the relay");
		TerminateProcess(GetCurrentProcess(), 1);
		ExitProcess(1);
	}
	DWORD got = 0;
	GetOverlappedResult(dev, &ov, &got, FALSE);
}

bool control(HANDLE dev, DWORD code, void *in, DWORD inLen, void *out, DWORD outLen, DWORD &got) {
	Handle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (!done) return false;
	OVERLAPPED ov{};
	ov.hEvent = done.get();
	if (DeviceIoControl(dev, code, in, inLen, out, outLen, &got, &ov)) return true;
	if (GetLastError() != ERROR_IO_PENDING) return false;
	HANDLE hs[] = {done.get(), g_stop};
	DWORD w = WaitForMultipleObjects(g_stop ? 2 : 1, hs, FALSE, 2000);
	if (w == WAIT_OBJECT_0) return GetOverlappedResult(dev, &ov, &got, FALSE) != FALSE;
	DWORD err = w == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED;
	if (w == WAIT_FAILED) err = GetLastError();
	logLine(L"I/O 0x%lx interrupted (%lu); cancelling", code, err);
	cancelAndDrain(dev, ov);
	SetLastError(err);
	return false;
}

// The display's brightness control: one feature value on its HID "Monitor" collection.
class Panel {
  public:
	Panel() = default;
	Panel(const Panel &) = delete;
	Panel &operator=(const Panel &) = delete;
	~Panel() { close(); }
	bool isOpen() const { return dev_ != INVALID_HANDLE_VALUE; }

	bool open() {
		close();
		DWORD error = ERROR_NOT_FOUND;
		GUID hidGuid;
		HidD_GetHidGuid(&hidGuid);
		HDEVINFO set = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
		if (set == INVALID_HANDLE_VALUE) return false;
		SP_DEVICE_INTERFACE_DATA ifc{};
		ifc.cbSize = sizeof(ifc);
		for (DWORD i = 0; !isOpen() && SetupDiEnumDeviceInterfaces(set, nullptr, &hidGuid, i, &ifc); ++i) {
			DWORD need = 0;
			SetupDiGetDeviceInterfaceDetailW(set, &ifc, nullptr, 0, &need, nullptr);
			if (need == 0) continue;
			std::vector<BYTE> buf(need);
			auto *detail   = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buf.data());
			detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
			if (!SetupDiGetDeviceInterfaceDetailW(set, &ifc, detail, need, nullptr, nullptr)) continue;
			std::wstring path = detail->DevicePath;
			std::wstring lower = path;
			std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
			if (lower.find(kDisplayUsbId) == std::wstring::npos) continue;
			tryOpen(path, error);
		}
		SetupDiDestroyDeviceInfoList(set);
		if (!isOpen()) SetLastError(error);
		return isOpen();
	}

	void close() {
		if (prep_) HidD_FreePreparsedData(prep_);
		if (dev_ != INVALID_HANDLE_VALUE) CloseHandle(dev_);
		prep_ = nullptr;
		dev_  = INVALID_HANDLE_VALUE;
	}

	bool get(ULONG *raw) {
		if (!isOpen()) return false;
		std::vector<BYTE> report(reportLen_, 0);
		report[0] = reportId_;
		if (!readFeature(report)) return false;
		return readBrightness(report, raw);
	}

	// Reads the report first and changes only the brightness field, so anything else the
	// display keeps on the same report goes back as it was.
	bool set(ULONG raw, int *verified = nullptr) {
		if (!isOpen()) return false;
		std::vector<BYTE> report(reportLen_, 0);
		report[0] = reportId_;
		if (!readFeature(report)) return false;
		ULONG before = 0;
		if (!readBrightness(report, &before)) return false;
		if (verified) *verified = toPercent(before);
		if (HidP_SetUsageValue(HidP_Feature, kPageMonitor, link_, kUsageBrightness, raw, prep_,
		                       reinterpret_cast<PCHAR>(report.data()), reportLen_) != HIDP_STATUS_SUCCESS) {
			SetLastError(ERROR_INVALID_DATA);
			return false;
		}
		DWORD got = 0;
		if (!control(dev_, IOCTL_HID_SET_FEATURE, report.data(), reportLen_, nullptr, 0, got)) return false;
		g_lastIo = GetTickCount64();
		return true;
	}

	int toPercent(ULONG raw) const { return logic::toPercent(raw, min_, max_); }
	ULONG fromPercent(int pct) const { return logic::fromPercent(pct, min_, max_); }

  private:
	bool readBrightness(std::vector<BYTE> &report, ULONG *raw) {
		if (HidP_GetUsageValue(HidP_Feature, kPageMonitor, link_, kUsageBrightness, raw, prep_,
		                       reinterpret_cast<PCHAR>(report.data()), reportLen_) != HIDP_STATUS_SUCCESS) {
			SetLastError(ERROR_INVALID_DATA);
			return false;
		}
		g_lastRead = GetTickCount64();
		return true;
	}

	bool readFeature(std::vector<BYTE> &report) {
		DWORD got = 0;
		if (!control(dev_, IOCTL_HID_GET_FEATURE, nullptr, 0, report.data(), reportLen_, got)) return false;
		// FeatureReportByteLength is the maximum across report IDs. This
		// brightness report needs at least the 32-bit value and its ID.
		if (got < sizeof(ULONG) + (reportId_ ? 1UL : 0UL)) {
			SetLastError(ERROR_INVALID_DATA);
			return false;
		}
		g_lastIo = GetTickCount64();
		return true;
	}

	void tryOpen(const std::wstring &path, DWORD &error) {
		HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		                       OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
		if (h == INVALID_HANDLE_VALUE) {
			if (GetLastError() == ERROR_ACCESS_DENIED) error = ERROR_ACCESS_DENIED;
			return;
		}
		PHIDP_PREPARSED_DATA prep = nullptr;
		HIDP_CAPS caps{};
		if (HidD_GetPreparsedData(h, &prep) && HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS &&
		    caps.FeatureReportByteLength && caps.NumberFeatureValueCaps > 0) {
			std::vector<HIDP_VALUE_CAPS> values(caps.NumberFeatureValueCaps);
			USHORT count = caps.NumberFeatureValueCaps;
			if (HidP_GetValueCaps(HidP_Feature, values.data(), &count, prep) == HIDP_STATUS_SUCCESS) {
				for (USHORT i = 0; i < count; ++i) {
					const HIDP_VALUE_CAPS &v = values[i];
					if (v.UsagePage != kPageMonitor) continue;
					bool match = v.IsRange ? (v.Range.UsageMin <= kUsageBrightness && kUsageBrightness <= v.Range.UsageMax)
					                       : (v.NotRange.Usage == kUsageBrightness);
					if (!match || v.LogicalMax <= v.LogicalMin || v.LogicalMin < 0) continue;
					dev_       = h;
					prep_      = prep;
					reportId_  = v.ReportID;
					reportLen_ = caps.FeatureReportByteLength;
					link_      = v.LinkCollection;
					min_       = (ULONG)v.LogicalMin;
					max_       = (ULONG)v.LogicalMax;
					return;
				}
			}
		}
		if (prep) HidD_FreePreparsedData(prep);
		CloseHandle(h);
	}

	HANDLE               dev_  = INVALID_HANDLE_VALUE;
	PHIDP_PREPARSED_DATA prep_ = nullptr;
	UCHAR                reportId_  = 0;
	USHORT               reportLen_ = 0;
	USHORT               link_      = 0;
	ULONG                min_ = 0, max_ = 0;
};

/* -------------------------------------------------------------- plan watch */

// Requests the driver never sees. A level set through WmiSetBrightness (Logi Options+ for the
// MX Keys, scripts) changes the power plan's display brightness, and the Display Enhancement
// Service then applies it - unless the value equals one it applied itself in the last 1-3 s,
// which it takes for the echo of its own write and drops. Reversing direction with brightness
// keys hits exactly that (42 -> 32 -> 42): the press is lost, and Windows and the panel
// disagree. The plan setting itself always changes, so it is watched here too.
//
// GUID_VIDEO_NORMAL_LEVEL, the "Display brightness" power setting.
constexpr GUID kPlanBrightness = {0xaded5e82, 0xb909, 0x4619, {0x99, 0x49, 0xf5, 0xd7, 0x1d, 0xac, 0x0b, 0xcb}};
HANDLE g_plan = nullptr;   // auto reset: the plan brightness changed
struct PlanChange {
	long pct = -1;
	ULONGLONG tick = 0;
	unsigned generation = 0;
};

std::mutex g_planLock;
PlanChange g_change;
PlanChange latestPlan() {
	std::lock_guard lock(g_planLock);
	return g_change;
}
std::atomic<unsigned> g_resume{0};
bool g_watchResume = false;
bool g_raw = false;      // --raw: watch the plan setting, but only to log it

ULONG CALLBACK onPlanBrightness(PVOID, ULONG type, PVOID setting) {
	if (type != PBT_POWERSETTINGCHANGE || !setting) return 0;
	const auto *s = static_cast<const POWERBROADCAST_SETTING *>(setting);
	if (s->DataLength < sizeof(DWORD) || !IsEqualGUID(s->PowerSetting, kPlanBrightness)) return 0;
	long pct  = (long)std::min<DWORD>(*reinterpret_cast<const DWORD *>(s->Data), 100);
	{
		std::lock_guard lock(g_planLock);
		if (g_change.pct == pct) return 0;
		if (g_change.pct < 0) {
			g_change.pct = pct;   // initial report on registering
			return 0;
		}
		g_change = {pct, GetTickCount64(), g_change.generation + 1};
	}
	if (!SetEvent(g_plan)) logLine(L"signalling a plan change failed (%lu)", GetLastError());
	return 0;
}

ULONG CALLBACK onPower(PVOID, ULONG type, PVOID) {
	if (type == PBT_APMRESUMEAUTOMATIC || type == PBT_APMRESUMESUSPEND) ++g_resume;
	return 0;
}

/* ----------------------------------------------------------------- bridge */

// Windows level for diagnostics, read through the legacy \\.\LCD device.
int windowsLevel() {
	constexpr DWORD kIoctlVideoQueryDisplayBrightness = 0x00230498;   // CTL_CODE(FILE_DEVICE_VIDEO, 0x126, ...)
	HANDLE lcd = CreateFileW(L"\\\\.\\LCD", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
	                         OPEN_EXISTING, 0, nullptr);
	if (lcd == INVALID_HANDLE_VALUE) return -1;
	UCHAR out[3] = {};   // DISPLAY_BRIGHTNESS: policy, AC level, DC level
	DWORD got    = 0;
	BOOL  ok     = DeviceIoControl(lcd, kIoctlVideoQueryDisplayBrightness, nullptr, 0, out, sizeof(out), &got, nullptr);
	CloseHandle(lcd);
	return (ok && got >= 3) ? (int)out[1] : -1;
}

bool sendReport(HANDLE dev, unsigned long applied, int pct) {
	SBPP_REPORT r{};
	r.Version         = SBPP_BRIDGE_VERSION;
	r.AppliedSequence = applied;
	r.Percent         = (unsigned long)std::clamp(pct, 0, 100);
	r.Flags           = SBPP_REPORT_ADJUSTABLE;

	DWORD got = 0;
	if (control(dev, IOCTL_SBPP_REPORT_LEVEL, &r, sizeof(r), nullptr, 0, got)) return true;
	g_lastError = GetLastError();
	return false;
}

// A completed write is useful for deduplication. Only a read can establish the
// physical fallback level if a subsequent write fails.
struct Brightness {
	int level = -1, verified = -1, pending = -1;
	unsigned resume = 0;

	bool current(int pct) const { return logic::current(level, pct, g_watchResume, resume, g_resume.load()); }
	void invalidate() {
		level = -1;
		setLevel(-1);
	}
};

bool apply(Panel &panel, Brightness &b, int pct, const wchar_t *why) {
	if (b.current(pct)) return true;
	unsigned epoch = g_resume.load();
	ULONG raw = panel.fromPercent(pct);
	if (!panel.set(raw, &b.verified)) {
		DWORD err = GetLastError();
		b.invalidate();
		// A re-enumerated device may have a different logical range.
		if (WaitForSingleObject(g_stop, 0) != WAIT_TIMEOUT || !panel.open() ||
		    !panel.set(raw = panel.fromPercent(pct), &b.verified)) {
			DWORD retry = GetLastError();
			logLine(L"%s: %d%% - writing the panel failed (%lu, then %lu)", why, pct, err, retry);
			panel.close();
			SetLastError(retry);
			return false;
		}
	}
	logLine(L"%s: %d%% -> %d%% (raw %lu)", why, b.level, pct, raw);
	b.resume = epoch;
	b.level = pct;
	return true;
}

bool stopped(DWORD waitMs) { return WaitForSingleObject(g_stop, waitMs) != WAIT_TIMEOUT; }

// Keep draining requests during USB outages. Protocol v1 loses requests made
// without a bridge client, so keep this connection until the bridge itself goes.
void session(HANDLE dev, Brightness &b) {
	Panel panel;
	Handle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (!ready) {
		g_lastError = GetLastError();
		logLine(L"creating the request event failed (%lu)", GetLastError());
		return;
	}
	OVERLAPPED ov{};
	ov.hEvent = ready.get();
	SBPP_REQUEST req{};
	bool waiting = false;
	ULONG applied = 0;
	logic::Plan plan;
	ULONGLONG nextHealth = 0;
	unsigned seen = latestPlan().generation;
	auto missing = [&](DWORD error) {
		plan = {};
		seen = latestPlan().generation;
		if ((Link)g_link.load() != Link::NoPanel) logLine(L"waiting for the panel");
		panel.close();
		b.invalidate();
		setLink(Link::NoPanel);
		nextHealth = GetTickCount64() + 3000;
		publish(error);
	};
	auto report = [&](int level) {
		if (!sendReport(dev, applied, level)) {
			logLine(L"reporting the panel level failed (%lu)", GetLastError());
			return false;
		}
		setLink(Link::Connected);
		publish();
		return true;
	};
	auto change = [&](int pct, const wchar_t *why) {
		if (!panel.isOpen()) {
			b.pending = pct;
			return true;
		}
		b.pending = -1;
		if (apply(panel, b, pct, why)) {
			setLevel(b.level);
			return report(b.level);
		}
		missing(GetLastError());
		return b.verified < 0 || sendReport(dev, applied, b.verified);
	};
	auto onRequest = [&](DWORD got) {
		if (got != sizeof(req) || req.Version != SBPP_BRIDGE_VERSION || req.Percent > 100 || req.Reserved) {
			g_lastError = ERROR_INVALID_DATA;
			logLine(L"invalid bridge request (size %lu, version %lu)", got, req.Version);
			return false;
		}
		plan.request((long)req.Percent, GetTickCount64());
		applied = req.Sequence;
		return change((int)req.Percent, fmt(L"request %lu", applied).c_str());
	};

	while (!stopped(0)) {
		if (!waiting) {
			ResetEvent(ov.hEvent);
			DWORD got = 0;
			if (DeviceIoControl(dev, IOCTL_SBPP_WAIT_REQUEST, nullptr, 0, &req, sizeof(req), &got, &ov)) {
				if (!onRequest(got)) break;   // a request was already waiting
				continue;
			}
			if (GetLastError() != ERROR_IO_PENDING) {
				DWORD error = GetLastError();
				g_lastError = error;
				logLine(L"the driver ended the session (%lu)", error);
				break;
			}
			waiting = true;
		}

		unsigned planGeneration = latestPlan().generation;
		ULONGLONG now  = GetTickCount64();
		ULONGLONG wake = (plan.pending >= 0) ? plan.due : nextHealth;
		DWORD     wait = (wake > now) ? (DWORD)(wake - now) : 0;
		HANDLE    hs[3] = {g_stop, ov.hEvent, g_plan};
		DWORD     w     = WaitForMultipleObjects(3, hs, FALSE, wait);

		if (w == WAIT_OBJECT_0) break;
		if (w == WAIT_OBJECT_0 + 1) {
			DWORD got = 0;
			waiting   = false;
			if (!GetOverlappedResult(dev, &ov, &got, FALSE)) {
				DWORD error = GetLastError();
				g_lastError = error;
				logLine(L"the driver ended the session (%lu)", error);
				break;
			}
			if (!onRequest(got)) break;
			continue;
		}
		if (w == WAIT_OBJECT_0 + 2) {
			auto [pct, tick, generation] = latestPlan();
			if (generation == seen) continue;
			seen = generation;
			if (!panel.isOpen()) continue;
			long skipped = plan.observe(pct, tick);
			if (plan.pending < 0) continue;
			if (skipped >= 0 && !b.current(skipped)) {
				if (g_raw) {
					logLine(L"raw: plan change to %ld%% was skipped by the service - not applied", skipped);
				} else if (!change((int)skipped, L"plan change the service skipped")) break;
			}
			logLine(L"plan setting now %ld%% (panel %d%%, last request %ld%%)", pct, b.level, plan.last);
			continue;
		}
		if (w != WAIT_TIMEOUT) break;

		now = GetTickCount64();
		if (long pct = plan.expire(now); pct >= 0) {
			if (g_raw) {
				if (!b.current(pct)) logLine(L"raw: dropped plan change to %ld%% - not applied", pct);
			} else if (!b.current(pct) && !change((int)pct, L"plan change the service dropped")) break;
			continue;
		}
		if (now >= nextHealth) {
			bool reopening = !panel.isOpen();
			if (reopening && !panel.open()) {
				missing(GetLastError());
				continue;
			}
			if (reopening) b.invalidate();
			unsigned epoch = g_resume.load();
			ULONG raw = 0;
			if (!panel.get(&raw)) {
				DWORD error = GetLastError();
				logLine(L"reading the panel failed (%lu); reopening", error);
				missing(error);
				continue;
			}
			nextHealth = GetTickCount64() + 5000;
			int actual = panel.toPercent(raw);
			// A request may have completed during the read. Leave the events
			// untouched and let the normal wait consume them in priority order.
			if (!logic::acceptRead(epoch, g_resume.load(), planGeneration, latestPlan().generation,
			                       WaitForSingleObject(ov.hEvent, 0) == WAIT_OBJECT_0)) {
				b.invalidate();
				nextHealth = 0;
				continue;
			}
			bool changed = b.level != actual || b.resume != epoch;
			b.resume = epoch;
			b.verified = b.level = actual;
			if (b.pending >= 0) {
				if (!change(b.pending, L"request while disconnected")) break;
			} else if (changed) {
				logLine(L"panel reads %d%% (raw %lu)", actual, raw);
				setLevel(actual);
				if (!report(actual)) break;
			} else {
				publish();
			}
		}
	}

	if (waiting) cancelAndDrain(dev, ov);
}

// The relay itself: reconnects until stop. Runs on its own thread.
void relayLoop() {
	Brightness b;
	bool saidNoDriver = false;
	while (!stopped(0)) {
		HANDLE dev = CreateFileW(SBPP_BRIDGE_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
		                         FILE_FLAG_OVERLAPPED, nullptr);
		if (dev == INVALID_HANDLE_VALUE) {
			DWORD err = GetLastError();
			if (!saidNoDriver)
				logLine(err == ERROR_FILE_NOT_FOUND ? L"the SbppMonFilter driver is not there (%lu); waiting for it"
				                                    : L"the driver would not accept a connection (%lu) - another client "
				                                      L"may hold it; retrying",
				        err);
			saidNoDriver = true;
			setLink(Link::NoDriver);
			publish(err);
			stopped(3000);
			continue;
		}
		saidNoDriver = false;

		// All session exits, including setup failures, clear the published connection.
		session(dev, b);
		b.invalidate();
		setLink(Link::NoDriver);
		publish();
		CloseHandle(dev);
		logLine(L"disconnected from the driver");
		stopped(2000);   // back off before reconnecting
	}
}

DWORD WINAPI relayThread(LPVOID) {
	relayLoop();
	return 0;
}

/* ------------------------------------------------------------------- tray */

// Brightness set from the tray goes through Windows, like any other slider: the power plan's
// display brightness is written and the plan re-applied. The Display Enhancement Service
// then sets the level through the driver, and if it drops the change the plan watch applies
// it. Windows stays the owner of the level, and its own sliders follow.
constexpr GUID kVideoSubgroup = {0x7516b95f, 0xf776, 0x4464, {0x8c, 0x53, 0x06, 0x16, 0x7f, 0x40, 0xcc, 0x99}};

bool setWindowsBrightness(int pct) {
	GUID *scheme = nullptr;
	DWORD rc     = PowerGetActiveScheme(nullptr, &scheme);
	if (rc == ERROR_SUCCESS) {
		DWORD v = (DWORD)std::clamp(pct, 0, 100);
		SYSTEM_POWER_STATUS power{};
		if (!GetSystemPowerStatus(&power)) rc = GetLastError();
		// Battery only when Windows says so: a desktop may report the line as unknown (255).
		else if (power.ACLineStatus == 0) rc = PowerWriteDCValueIndex(nullptr, scheme, &kVideoSubgroup, &kPlanBrightness, v);
		else rc = PowerWriteACValueIndex(nullptr, scheme, &kVideoSubgroup, &kPlanBrightness, v);
		if (rc == ERROR_SUCCESS) rc = PowerSetActiveScheme(nullptr, scheme);
		LocalFree(scheme);
	}
	if (rc != ERROR_SUCCESS) {
		g_lastError = rc;
		logLine(L"tray: setting %d%% through the power plan failed (%lu)", pct, rc);
	}
	return rc == ERROR_SUCCESS;
}

constexpr UINT kIconId = 1;
enum : UINT { kCmdSlider = 100, kCmdSettings, kCmdCopy, kCmdLog, kCmdRestart, kCmdQuit };

UINT  g_taskbarCreated = 0;   // Explorer restarted: the icon has to be added again
HICON g_iconLive = nullptr, g_iconWait = nullptr;
bool  g_restart  = false;

// The tray thread checks freshness even when no new level arrives.
bool live() {
	ULONGLONG io = g_lastIo.load();
	return (Link)g_link.load() == Link::Connected && io && GetTickCount64() - io <= kFreshMs;
}

// A small sun, drawn in code.
HICON makeIcon(int size, bool live) {
	BITMAPV5HEADER bi{};
	bi.bV5Size        = sizeof(bi);
	bi.bV5Width       = size;
	bi.bV5Height      = -size;
	bi.bV5Planes      = 1;
	bi.bV5BitCount    = 32;
	bi.bV5Compression = BI_BITFIELDS;
	bi.bV5RedMask     = 0x00FF0000;
	bi.bV5GreenMask   = 0x0000FF00;
	bi.bV5BlueMask    = 0x000000FF;
	bi.bV5AlphaMask   = 0xFF000000;
	void   *bits = nullptr;
	HDC     dc   = GetDC(nullptr);
	HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
	ReleaseDC(nullptr, dc);
	if (!color || !bits) return nullptr;

	const double c = size / 2.0, core = size * 0.25, hole = size * 0.14;
	const double rayIn = size * 0.35, rayOut = size * 0.49, rayHalf = size * 0.06;
	const double step  = 3.14159265358979323846 / 4;
	const DWORD  rgb   = live ? 0xFFC42E : 0x9A9A9A;
	auto *px = static_cast<DWORD *>(bits);
	for (int y = 0; y < size; ++y)
		for (int x = 0; x < size; ++x) {
			int hits = 0;   // 4x4 samples per pixel, for smooth edges
			for (int sy = 0; sy < 4; ++sy)
				for (int sx = 0; sx < 4; ++sx) {
					double dx = x + (sx + 0.5) / 4 - c, dy = y + (sy + 0.5) / 4 - c;
					double d  = std::sqrt(dx * dx + dy * dy);
					bool   in = d <= core && (live || d >= hole);
					if (!in && d >= rayIn && d <= rayOut) {
						double a   = std::atan2(dy, dx);
						double ray = std::round(a / step) * step;
						in         = d * std::fabs(std::sin(a - ray)) <= rayHalf;
					}
					hits += in ? 1 : 0;
				}
			DWORD alpha        = (DWORD)(hits * 255 / 16);
			px[y * size + x]   = (alpha << 24) | (alpha ? rgb : 0);
		}

	std::vector<BYTE> zeros((size_t)((size + 15) / 16 * 2) * (size_t)size, 0);
	HBITMAP  mask = CreateBitmap(size, size, 1, 1, zeros.data());
	ICONINFO ii{TRUE, 0, 0, mask, color};
	HICON    icon = CreateIconIndirect(&ii);
	DeleteObject(mask);
	DeleteObject(color);
	return icon;
}

void makeIcons() {
	if (g_iconLive) DestroyIcon(g_iconLive);
	if (g_iconWait) DestroyIcon(g_iconWait);
	int size   = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
	g_iconLive = makeIcon(size, true);
	g_iconWait = makeIcon(size, false);
}

std::wstring statusText() {
	int lvl = g_level.load();
	switch ((Link)g_link.load()) {
	case Link::Connected:
		if (!live()) return L"waiting for panel I/O";
		return lvl >= 0 ? fmt(L"%d%% - connected%s", lvl, g_raw ? L" (raw mode)" : L"") : L"connected";
	case Link::NoPanel: return L"waiting for the Studio Display";
	case Link::NoDriver: return L"waiting for the brightness driver";
	default: return L"starting";
	}
}

constexpr UINT_PTR kTrayTimer = 1;
unsigned g_retries = 0;
bool g_wasLive = false;

void trayIcon(HWND wnd, DWORD action) {
	g_wasLive = live();
	NOTIFYICONDATAW nid{};
	nid.cbSize           = sizeof(nid);
	nid.hWnd             = wnd;
	nid.uID              = kIconId;
	nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
	nid.uCallbackMessage = kMsgTray;
	nid.hIcon            = g_wasLive ? g_iconLive : g_iconWait;
	std::wstring tip     = L"Studio Display brightness\n" + statusText();
	wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
	if (action == NIM_MODIFY && Shell_NotifyIconW(NIM_MODIFY, &nid)) {
		g_retries = 0;
		return;
	}
	if (Shell_NotifyIconW(NIM_ADD, &nid)) {
		g_retries = 0;
		nid.uVersion = NOTIFYICON_VERSION_4;
		Shell_NotifyIconW(NIM_SETVERSION, &nid);
	} else if (++g_retries == 31) {
		logLine(L"tray: Explorer did not accept the icon after 30 retries");
	}
}

void trayIconRemove(HWND wnd) {
	NOTIFYICONDATAW nid{};
	nid.cbSize = sizeof(nid);
	nid.hWnd   = wnd;
	nid.uID    = kIconId;
	Shell_NotifyIconW(NIM_DELETE, &nid);
}

/* --- the slider: a small popup by the icon, hidden again when it loses focus */

struct Slider {
	HWND      wnd = nullptr, track = nullptr, label = nullptr;
	HFONT     font = nullptr;
	int       pending = -1, sent = -1;
	bool      timer = false, deferred = false;
	ULONGLONG hiddenAt = 0;
} g_slider;

void sliderLabel(int pct) { SetWindowTextW(g_slider.label, fmt(L"Studio Display brightness  %d%%", pct).c_str()); }

void refreshSlider() {
	g_slider.deferred = false;
	int pct = g_level.load();
	bool enabled = live() && pct >= 0;
	EnableWindow(g_slider.track, enabled);
	if (!enabled) {
		g_slider.pending = g_slider.sent = -1;
		SetWindowTextW(g_slider.label, L"Waiting for the display or driver...");
		return;
	}
	if (GetCapture() == g_slider.track || g_slider.pending >= 0) {
		g_slider.deferred = true;
		return;
	}
	SendMessageW(g_slider.track, TBM_SETPOS, TRUE, pct);
	sliderLabel(pct);
	if (g_slider.sent != pct) g_slider.sent = -1;
}

void sliderFlush() {
	KillTimer(g_slider.wnd, 1);
	g_slider.timer = false;
	int pct = g_slider.pending;
	g_slider.pending = -1;
	if (pct >= 0 && pct != g_slider.sent) {
		if (live() && setWindowsBrightness(pct)) g_slider.sent = pct;
		else refreshSlider();
	}
}

LRESULT CALLBACK sliderProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
	case WM_HSCROLL: {
		int pct = (int)SendMessageW(g_slider.track, TBM_GETPOS, 0, 0);
		sliderLabel(pct);
		g_slider.pending = pct;
		if (LOWORD(wp) == TB_ENDTRACK) sliderFlush();
		else if (!g_slider.timer)   // a drag sends many; pass on one every 80 ms
			g_slider.timer = SetTimer(wnd, 1, 80, nullptr) != 0;
		return 0;
	}
	case WM_TIMER: sliderFlush(); return 0;
	case WM_ACTIVATE:
		if (LOWORD(wp) == WA_INACTIVE) {
			sliderFlush();
			ShowWindow(wnd, SW_HIDE);
			g_slider.hiddenAt = GetTickCount64();
		}
		return 0;
	case WM_CTLCOLORSTATIC:
		SetBkColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOW));
		SetTextColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOWTEXT));
		return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
	case WM_CLOSE: ShowWindow(wnd, SW_HIDE); return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

void showSlider(POINT at) {
	if (IsWindowVisible(g_slider.wnd)) return;
	if (GetTickCount64() - g_slider.hiddenAt < 300) return;   // this click is what just closed it
	HINSTANCE inst = GetModuleHandleW(nullptr);
	if (!g_slider.wnd) {
		g_slider.wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"SdbRelaySlider", L"Studio Display brightness",
		                               WS_POPUP | WS_BORDER, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
		g_slider.label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, g_slider.wnd, nullptr,
		                                 inst, nullptr);
		g_slider.track = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
		                                 0, 0, 10, 10, g_slider.wnd, nullptr, inst, nullptr);
		if (!g_slider.wnd || !g_slider.track) return;
		SendMessageW(g_slider.track, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
		SendMessageW(g_slider.track, TBM_SETPAGESIZE, 0, 10);
		SendMessageW(g_slider.track, TBM_SETLINESIZE, 0, 1);
	}

	// Size for the monitor the icon is on, and keep it inside that monitor's work area.
	UINT dpi = GetDpiForWindow(g_slider.wnd);
	auto px  = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
	if (!g_slider.font) {
		NONCLIENTMETRICSW ncm{};
		ncm.cbSize = sizeof(ncm);
		if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi))
			g_slider.font = CreateFontIndirectW(&ncm.lfMessageFont);
		if (g_slider.font) SendMessageW(g_slider.label, WM_SETFONT, (WPARAM)g_slider.font, FALSE);
	}
	int w = px(280), h = px(76);
	MONITORINFO mi{};
	mi.cbSize = sizeof(mi);
	GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), &mi);
	RECT wa = mi.rcWork;
	int  x  = std::clamp((int)at.x - w / 2, (int)wa.left + px(8), (int)wa.right - w - px(8));
	int  y  = (int)at.y - h - px(16);
	if (y < wa.top) y = (int)at.y + px(16);   // taskbar at the top of the screen
	y = std::clamp(y, (int)wa.top + px(8), (int)wa.bottom - h - px(8));
	SetWindowPos(g_slider.wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
	MoveWindow(g_slider.label, px(14), px(10), w - px(28), px(20), FALSE);
	MoveWindow(g_slider.track, px(8), px(34), w - px(16), px(32), FALSE);

	g_slider.pending = g_slider.sent = -1;
	refreshSlider();
	ShowWindow(g_slider.wnd, SW_SHOW);
	SetForegroundWindow(g_slider.wnd);
	SetFocus(g_slider.track);
}

/* --- the icon's window and menu */

std::wstring versionText() {
	return fmt(L"sdb-relay 0.5.0, bridge protocol %d, commit %hs", SBPP_BRIDGE_VERSION, STRINGIFY(SDB_COMMIT));
}

bool copyDiagnostics(HWND wnd) {
	auto level = [](int pct) -> std::wstring { return pct < 0 ? L"unknown" : fmt(L"%d%%", pct); };
	ULONGLONG io = g_lastIo.load();
	std::wstring age = io ? fmt(L"%llu s", (GetTickCount64() - io) / 1000) : L"never";
	std::wstring text = versionText() + fmt(L"\r\nSession: %lu\r\nLink: %s\r\nPanel: %s\r\nWindows: %s"
	                                        L"\r\nLast successful panel I/O: %s\r\nLast error: %lu\r\n",
	                                        g_sessionId, statusText().c_str(), level(g_level.load()).c_str(),
	                                        level(windowsLevel()).c_str(), age.c_str(), g_lastError.load());
	size_t bytes = (text.size() + 1) * sizeof(wchar_t);
	HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!data) return false;
	void *dest = GlobalLock(data);
	if (dest) {
		memcpy(dest, text.c_str(), bytes);
		GlobalUnlock(data);
		if (OpenClipboard(wnd)) {
			bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
			CloseClipboard();
			if (copied) return true;   // the clipboard owns data
		}
	}
	GlobalFree(data);
	return false;
}

void showMenu(HWND wnd, POINT at) {
	HMENU m = CreatePopupMenu();
	if (!m) return;
	AppendMenuW(m, MF_STRING | MF_GRAYED, 0, statusText().c_str());
	AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(m, MF_STRING, kCmdSlider, L"&Brightness...");
	AppendMenuW(m, MF_STRING, kCmdSettings, L"&Display settings");
	AppendMenuW(m, MF_STRING, kCmdCopy, L"&Copy diagnostics");
	AppendMenuW(m, MF_STRING, kCmdLog, L"Open &log");
	AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(m, MF_STRING, kCmdRestart, L"&Restart relay");
	AppendMenuW(m, MF_STRING, kCmdQuit, L"&Quit relay");
	SetForegroundWindow(wnd);   // so the menu closes when you click elsewhere
	UINT cmd = (UINT)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, at.x, at.y, wnd, nullptr);
	DestroyMenu(m);
	PostMessageW(wnd, WM_NULL, 0, 0);

	switch (cmd) {
	case kCmdSlider: showSlider(at); break;
	case kCmdSettings: ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr, SW_SHOWNORMAL); break;
	case kCmdCopy:
		if (!copyDiagnostics(wnd)) logLine(L"tray: could not copy diagnostics");
		break;
	case kCmdLog: ShellExecuteW(nullptr, L"open", logPath().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
	case kCmdRestart:
		logLine(L"tray: restart");
		g_restart = true;
		DestroyWindow(wnd);
		break;
	case kCmdQuit:
		logLine(L"tray: quit");
		DestroyWindow(wnd);
		break;
	}
}

LRESULT CALLBACK trayProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
	if (g_taskbarCreated && msg == g_taskbarCreated) {
		g_retries = 0;
		makeIcons();
		trayIcon(wnd, NIM_ADD);
		return 0;
	}
	switch (msg) {
	case WM_TIMER:
		if (wp != kTrayTimer) break;
		if (IsWindowVisible(g_slider.wnd) && (g_slider.deferred || live() != g_wasLive)) refreshSlider();
		if (g_retries && g_retries <= 30) trayIcon(wnd, NIM_ADD);
		else if (live() != g_wasLive) trayIcon(wnd, NIM_MODIFY);
		return 0;
	case kMsgState:
		if (IsWindowVisible(g_slider.wnd)) refreshSlider();
		trayIcon(wnd, NIM_MODIFY);
		return 0;
	case kMsgTray: {
		POINT at{GET_X_LPARAM(wp), GET_Y_LPARAM(wp)};
		switch (LOWORD(lp)) {
		case NIN_SELECT:
		case NIN_KEYSELECT: showSlider(at); break;
		case WM_CONTEXTMENU: showMenu(wnd, at); break;
		}
		return 0;
	}
	case WM_DISPLAYCHANGE:
	case WM_SETTINGCHANGE:
		makeIcons();
		trayIcon(wnd, NIM_MODIFY);
		return 0;
	case WM_CLOSE: DestroyWindow(wnd); return 0;
	case WM_DESTROY:
		g_tray.store(nullptr);
		trayIconRemove(wnd);
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

// Returns the icon's hidden window, or null (the relay then runs without an icon).
HWND createTray() {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
	InitCommonControlsEx(&icc);
	HINSTANCE inst = GetModuleHandleW(nullptr);

	WNDCLASSEXW wc{};
	wc.cbSize        = sizeof(wc);
	wc.lpfnWndProc   = trayProc;
	wc.hInstance     = inst;
	wc.lpszClassName = L"SdbRelayTray";
	RegisterClassExW(&wc);
	wc.lpfnWndProc   = sliderProc;
	wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
	wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	wc.lpszClassName = L"SdbRelaySlider";
	RegisterClassExW(&wc);

	g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
	// A hidden top-level window, not a message-only one: only top-level windows hear the
	// TaskbarCreated broadcast.
	HWND wnd = CreateWindowExW(0, L"SdbRelayTray", L"sdb-relay", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
	if (!wnd) {
		logLine(L"tray: creating the icon's window failed (%lu); running without an icon", GetLastError());
		return nullptr;
	}
	// The relay runs unelevated, so this only matters if it is ever started elevated.
	ChangeWindowMessageFilterEx(wnd, g_taskbarCreated, MSGFLT_ALLOW, nullptr);
	makeIcons();
	g_tray.store(wnd);
	if (!SetTimer(wnd, kTrayTimer, 1000, nullptr)) logLine(L"tray: timer failed (%lu)", GetLastError());
	trayIcon(wnd, NIM_ADD);
	return wnd;
}

enum ExitCode { Failed = 1, Usage = 2, NotRunning = 3, NoPanel = 4, NoDriver = 5, Denied = 6, Stale = 7 };

DWORD userSid(std::wstring &sid) {
	HANDLE h = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h)) return GetLastError();
	Handle token(h);
	DWORD size = 0;
	GetTokenInformation(h, TokenUser, nullptr, 0, &size);
	if (!size) return GetLastError();
	std::vector<BYTE> buf(size);
	if (!GetTokenInformation(h, TokenUser, buf.data(), size, &size)) return GetLastError();
	LPWSTR str = nullptr;
	if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid, &str)) return GetLastError();
	sid = str;
	LocalFree(str);
	return ERROR_SUCCESS;
}

std::wstring instanceName(const std::wstring &sid, bool local) {
	return (local ? L"Local\\StudioDisplayBrightnessRelay." : L"Global\\StudioDisplayBrightnessRelay.") + sid;
}

DWORD relayRunning(std::wstring &name) {
	std::wstring sid;
	DWORD err = userSid(sid);
	if (err) return err;
	DWORD globalError = ERROR_FILE_NOT_FOUND;
	for (bool local : {false, true}) {
		name = instanceName(sid, local);
		Handle mutex(OpenMutexW(SYNCHRONIZE, FALSE, name.c_str()));
		if (mutex) return ERROR_SUCCESS;
		err = GetLastError();
		if (!local) globalError = err;
	}
	return globalError != ERROR_FILE_NOT_FOUND ? globalError : err;
}

DWORD createInstance(const std::wstring &name, SECURITY_ATTRIBUTES &sa, Handle &mutex, Handle &stop) {
	SetLastError(ERROR_SUCCESS);
	mutex.reset(CreateMutexW(&sa, FALSE, name.c_str()));
	DWORD err = GetLastError();
	if (!mutex || err == ERROR_ALREADY_EXISTS) return err;
	SetLastError(ERROR_SUCCESS);
	stop.reset(CreateEventW(&sa, TRUE, FALSE, (name + L".Stop").c_str()));
	err = GetLastError();
	if (!stop || err == ERROR_ALREADY_EXISTS) return err;
	return ERROR_SUCCESS;
}

int run(bool tray) {
	std::wstring sid;
	DWORD err = userSid(sid);
	if (err) {
		print(L"Cannot read the user SID (%lu)", err);
		return err == ERROR_ACCESS_DENIED ? Denied : Failed;
	}
	std::wstring acl = L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)(A;;GA;;;BA)";
	SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1,
	                                                         &sa.lpSecurityDescriptor, nullptr)) {
		print(L"Cannot secure the relay objects (%lu)", GetLastError());
		return Failed;
	}
	Handle mutex, stop;
	// The mutex is an existence marker. Close it last, even on partial startup.
	DWORD globalError = createInstance(instanceName(sid, false), sa, mutex, stop);
	bool local = globalError && globalError != ERROR_ALREADY_EXISTS;
	err = globalError;
	if (local) {
		mutex.reset();
		err = createInstance(instanceName(sid, true), sa, mutex, stop);
	}
	LocalFree(sa.lpSecurityDescriptor);
	if (err == ERROR_ALREADY_EXISTS && !stop) {
		print(L"A relay is already running.");
		return Failed;
	}
	openLog();
	if (local) logLine(L"Global relay objects failed (%lu); falling back to Local", globalError);
	if (err == ERROR_ALREADY_EXISTS) {
		logLine(L"refusing to reuse a pre-existing stop event (possibly already signalled)");
		return Failed;
	}
	if (err) {
		logLine(L"creating the relay objects failed (%lu)", err);
		return err == ERROR_ACCESS_DENIED ? Denied : Failed;
	}
	g_stop = stop.get();
	Handle plan(CreateEventW(nullptr, FALSE, FALSE, nullptr));
	if (!plan) return Failed;
	g_plan = plan.get();
	ProcessIdToSessionId(GetCurrentProcessId(), &g_sessionId);
	g_snapshot.reset(CreateFileW(snapshotPath(local).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
	                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
	if (!g_snapshot) logLine(L"creating the relay status file failed (%lu)", GetLastError());
	logLine(L"sdb-relay started (pid %lu)%s%s", GetCurrentProcessId(),
	        g_raw ? L", raw mode: plan changes are logged, never applied" : L"", tray ? L"" : L", no tray icon");

	HPOWERNOTIFY                       planNotify = nullptr;
	DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS sub{onPlanBrightness, nullptr};
	GUID                               planGuid = kPlanBrightness;
	DWORD rc = PowerSettingRegisterNotification(&planGuid, DEVICE_NOTIFY_CALLBACK, &sub, &planNotify);
	if (rc != ERROR_SUCCESS) logLine(L"watching the plan brightness failed (%lu); dropped key presses will stay dropped", rc);

	HPOWERNOTIFY powerNotify = nullptr;
	DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS power{onPower, nullptr};
	rc = PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &power, &powerNotify);
	g_watchResume = rc == ERROR_SUCCESS;
	if (rc) logLine(L"registering resume notifications failed (%lu); disabling write deduplication", rc);

	HWND wnd = tray ? createTray() : nullptr;
	publish();
	Handle worker(CreateThread(nullptr, 0, relayThread, nullptr, 0, nullptr));
	int result = 0;
	if (!worker) {
		logLine(L"starting the relay thread failed (%lu)", GetLastError());
		if (wnd) DestroyWindow(wnd);
		result = Failed;
	} else {
		// Headless and tray modes both wait for stop or worker exit. Only the
		// window's quit message asks us to initiate shutdown.
		HANDLE hs[] = {worker.get(), g_stop};
		for (;;) {
			DWORD w = wnd ? MsgWaitForMultipleObjectsEx(2, hs, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
			              : WaitForMultipleObjects(2, hs, FALSE, INFINITE);
			if (w == WAIT_OBJECT_0 || w == WAIT_OBJECT_0 + 1) break;
			if (w == WAIT_OBJECT_0 + 2) {
				MSG msg;
				if (!PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) continue;
				if (msg.message != WM_QUIT) {
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
					continue;
				}
			} else {
				logLine(L"waiting for shutdown failed (%lu)", GetLastError());
				result = Failed;
			}
			if (!SetEvent(g_stop)) {
				logLine(L"signalling shutdown failed (%lu)", GetLastError());
				result = Failed;
			}
			break;
		}
		if (g_tray.load()) DestroyWindow(wnd);
		if (WaitForSingleObject(worker.get(), 8000) != WAIT_OBJECT_0) {
			logLine(L"worker did not exit within 8 seconds; terminating without restart");
			TerminateProcess(GetCurrentProcess(), Failed);
			ExitProcess(Failed);
		}
		worker.reset();
	}

	if (powerNotify) PowerUnregisterSuspendResumeNotification(powerNotify);
	if (planNotify) PowerSettingUnregisterNotification(planNotify);
	logLine(L"sdb-relay stopped");
	g_snapshot.reset();
	stop.reset();
	plan.reset();
	g_log.reset();
	mutex.reset();

	if (g_restart) {
		// Same program, same arguments. The old instance's mutex and driver handle are
		// closed by now; the new one retries the driver for a few seconds anyway.
		wchar_t exe[MAX_PATH];
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		std::wstring        cmdline = GetCommandLineW();
		STARTUPINFOW        si{sizeof(si)};
		PROCESS_INFORMATION pi{};
		if (CreateProcessW(exe, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
		} else {
			print(L"tray: starting the relay again failed (%lu)", GetLastError());
			return Failed;
		}
	}
	return result;
}

DWORD readSnapshot(bool local, Snapshot &s) {
	ProcessIdToSessionId(GetCurrentProcessId(), &g_sessionId);
	Handle file(CreateFileW(snapshotPath(local).c_str(), GENERIC_READ,
	                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
	if (!file) return GetLastError();
	DWORD got = 0;
	if (!ReadFile(file.get(), &s, sizeof(s), &got, nullptr)) return GetLastError();
	return got == sizeof(s) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

const wchar_t *boolean(bool v) { return v ? L"true" : L"false"; }

int status(bool json) {
	std::wstring name;
	DWORD err = relayRunning(name);
	Snapshot s{};
	DWORD state = err ? err : readSnapshot(name.starts_with(L"Local\\"), s);
	constexpr wchar_t key[] = L"SYSTEM\\CurrentControlSet\\Services\\SbppMonFilter\\Parameters";
	DWORD client = 0, size = sizeof(client);
	LSTATUS reg = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ClientConnected", RRF_RT_REG_DWORD, nullptr, &client, &size);
	// Registry data can outlive an attachment. Check the DOS link without opening it.
	wchar_t target[512];
	DWORD bridge = QueryDosDeviceW(L"SbppBridge", target, _countof(target)) ? ERROR_SUCCESS : GetLastError();
	ULONGLONG now = GetTickCount64();
	bool fresh = !state && now - s.tick <= kFreshMs;
	int result = 0;
	if (state == ERROR_ACCESS_DENIED || reg == ERROR_ACCESS_DENIED || bridge == ERROR_ACCESS_DENIED ||
	    (fresh && s.error == ERROR_ACCESS_DENIED)) result = Denied;
	else if (err == ERROR_FILE_NOT_FOUND) result = NotRunning;
	else if (err) result = Failed;
	else if (!fresh) result = Stale;
	else if (s.link == Link::NoPanel || s.link == Link::Starting) result = NoPanel;
	else if (bridge || reg || !client || s.link != Link::Connected) result = NoDriver;
	else if (!s.io || now - s.io > kFreshMs) result = Stale;

	std::wstring relay, driver, panel;
	if (!err || err == ERROR_FILE_NOT_FOUND) relay = fmt(L"\"running\":%s", boolean(!err));
	if (!state) relay += fmt(L",\"sessionId\":%lu,\"tray\":%s", s.sessionId, boolean(s.tray != 0));
	if (!bridge) driver = L"\"loaded\":true";
	if (!reg) {
		if (!driver.empty()) driver += L",";
		driver += fmt(L"\"connected\":%s", boolean(client != 0));
	}
	if (fresh && s.link == Link::Connected && !bridge && !reg && client)
		driver += fmt(L",\"protocol\":%lu", s.protocol);
	if (fresh && (s.link == Link::Connected || s.link == Link::NoPanel)) {
		panel = fmt(L"\"present\":%s", boolean(s.link == Link::Connected));
		if (s.level >= 0) panel += fmt(L",\"brightness\":%d", s.level);
	}
	if (!state && s.read) {
		if (!panel.empty()) panel += L",";
		panel += fmt(L"\"lastSuccessfulReadSecondsAgo\":%llu", (now - s.read) / 1000);
	}
	if (!state && s.io) {
		if (!panel.empty()) panel += L",";
		panel += fmt(L"\"lastSuccessfulIoSecondsAgo\":%llu", (now - s.io) / 1000);
	}
	if (json) {
		print(L"{\"relay\":{%s},\"driver\":{%s},\"panel\":{%s},\"windows\":{}}",
		      relay.c_str(), driver.c_str(), panel.c_str());
	} else {
		constexpr const wchar_t *messages[] = {L"healthy", L"relay lookup failed", L"usage", L"relay not running",
		                                       L"waiting for hardware", L"driver unavailable", L"access denied",
		                                       L"relay status missing or stale"};
		print(L"%s", messages[result]);
		if (!state) print(L"relay session %lu, tray %s", s.sessionId, boolean(s.tray != 0));
		if (!reg) print(L"driver client connected %s", boolean(client != 0));
		if (fresh && s.level >= 0) print(L"panel %d%%", s.level);
		if (!state && s.io) print(L"last successful panel I/O %llu seconds ago", (now - s.io) / 1000);
	}
	return result;
}

int setPanel(int pct) {
	Panel panel;
	if (!panel.open()) {
		print(L"no Studio Display brightness control found");
		return 1;
	}
	ULONG raw = panel.fromPercent(pct), back = 0;
	if (!panel.set(raw)) {
		print(L"writing the panel failed (%lu)", GetLastError());
		return 1;
	}
	if (!panel.get(&back)) {
		print(L"reading the panel back failed (%lu)", GetLastError());
		return Failed;
	}
	print(L"set %d%% (raw %lu); panel now reads raw %lu (%d%%)", pct, raw, back, panel.toPercent(back));
	return panel.toPercent(back) == pct ? 0 : Failed;
}

int stopRelay(int seconds) {
	std::wstring name;
	DWORD err = relayRunning(name);
	if (!err) {
		Handle stop(OpenEventW(EVENT_MODIFY_STATE, FALSE, (name + L".Stop").c_str()));
		if (!stop || !SetEvent(stop.get())) {
			err = GetLastError();
			print(L"cannot signal stop (%lu)", err);
			return err == ERROR_ACCESS_DENIED ? Denied : Failed;
		}
	} else if (err == ERROR_FILE_NOT_FOUND) {
		print(L"no relay is running");
		return NotRunning;
	} else {
		print(L"cannot check relay instance (%lu)", err);
		return err == ERROR_ACCESS_DENIED ? Denied : Failed;
	}
	print(L"asked the relay to stop");
	if (!seconds) return 0;
	ULONGLONG end = GetTickCount64() + (DWORD)seconds * 1000;
	for (;;) {
		// Never keep the marker alive while sleeping.
		Handle mutex(OpenMutexW(SYNCHRONIZE, FALSE, name.c_str()));
		if (!mutex) {
			err = GetLastError();
			if (err == ERROR_FILE_NOT_FOUND) return 0;
			print(L"cannot check shutdown (%lu)", err);
			return err == ERROR_ACCESS_DENIED ? Denied : Failed;
		}
		mutex.reset();
		if (GetTickCount64() >= end) {
			print(L"timed out waiting for relay shutdown");
			return Stale;
		}
		Sleep(50);
	}
}

int usage() {
	print(L"usage: sdb-relay [run [--raw] [--no-tray] | status [--json] | set <0..100> | stop [--wait [1..300]] | version | --help]");
	print(L"No arguments starts the tray relay. Stop waits in seconds (default 10 with --wait).");
	print(L"Exit codes: 0 success/healthy, 1 failure, 2 usage, 3 relay not running, 4 waiting for hardware,");
	print(L"            5 driver unavailable, 6 access denied, 7 stale/missing status or stop timeout.");
	return Usage;
}

int command(int argc, LPWSTR *argv) {
	if (argc == 1) return run(true);
	std::wstring cmd = argv[1];
	int n = 0;
	if (cmd == L"--help" && argc == 2) {
		usage();
		return 0;
	}
	if (cmd == L"version" && argc == 2) {
		print(L"%s", versionText().c_str());
		return 0;
	}
	if (cmd == L"run") {
		bool tray = true;
		for (int i = 2; i < argc; ++i) {
			std::wstring flag = argv[i];
			if (flag == L"--raw" && !g_raw) g_raw = true;
			else if (flag == L"--no-tray" && tray) tray = false;
			else return usage();
		}
		return run(tray);
	}
	if (cmd == L"status") {
		if (argc == 2) return status(false);
		if (argc == 3 && !wcscmp(argv[2], L"--json")) return status(true);
	}
	if (cmd == L"stop") {
		if (argc == 2) return stopRelay(0);
		if (argc >= 3 && !wcscmp(argv[2], L"--wait")) {
			if (argc == 3) return stopRelay(10);
			if (argc == 4 && number(argv[3], 300, n) && n) return stopRelay(n);
		}
	}
	if (cmd == L"set" && argc == 3 && number(argv[2], 100, n)) return setPanel(n);
	return usage();
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
	// A windowless program: commands print only when a shell handed it somewhere to print.
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	if (out && out != INVALID_HANDLE_VALUE) g_out = out;

	int     argc = 0;
	LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!argv || argc < 1) return Failed;
	int rc = command(argc, argv);
	LocalFree(argv);
	return rc;
}
