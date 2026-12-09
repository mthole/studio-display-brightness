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
//   sdb-relay status     print the panel's level and whether the driver and a relay are there
//   sdb-relay set <pct>  write a level straight to the panel (diagnostics; Windows is not told)
//   sdb-relay stop       ask the running relay to exit

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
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
#include <string>
#include <vector>

#include "sbpp_bridge.h"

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

constexpr wchar_t kInstanceMutex[] = L"Local\\StudioDisplayBrightnessRelay";
constexpr wchar_t kStopEvent[]     = L"Local\\StudioDisplayBrightnessRelay.Stop";

// The one display the driver bridges today: Studio Display (2022), USB 05AC:1114.
constexpr wchar_t kDisplayUsbId[] = L"vid_05ac&pid_1114";
// HID Monitor page, Brightness: one 32-bit feature value, hundredths of a nit.
constexpr USAGE kPageMonitor     = 0x0082;
constexpr USAGE kUsageBrightness = 0x0010;

/* ---------------------------------------------------------------- logging */

HANDLE g_log = INVALID_HANDLE_VALUE;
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
	writeUtf8(g_log, line);
	writeUtf8(g_out, line);
}

void print(const wchar_t *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	std::wstring msg = format(fmt, ap) + L"\r\n";
	va_end(ap);
	writeUtf8(g_out, msg);
}

std::wstring logPath() {
	PWSTR base = nullptr;
	std::wstring dir;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) dir = base;
	CoTaskMemFree(base);
	dir += L"\\StudioDisplayBrightness";
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir + L"\\relay.log";
}

void openLog() {
	std::wstring path = logPath();
	WIN32_FILE_ATTRIBUTE_DATA info{};
	if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > 1024 * 1024) {
		std::wstring old = path + L".old";
		MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
	}
	g_log = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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

/* ------------------------------------------------------------------ panel */

// The display's brightness control: one feature value on its HID "Monitor" collection.
class Panel {
  public:
	~Panel() { close(); }
	bool isOpen() const { return dev_ != INVALID_HANDLE_VALUE; }

	bool open() {
		close();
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
			tryOpen(path);
		}
		SetupDiDestroyDeviceInfoList(set);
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
		if (!HidD_GetFeature(dev_, report.data(), reportLen_)) return false;
		return HidP_GetUsageValue(HidP_Feature, kPageMonitor, link_, kUsageBrightness, raw, prep_,
		                          reinterpret_cast<PCHAR>(report.data()), reportLen_) == HIDP_STATUS_SUCCESS;
	}

	// Reads the report first and changes only the brightness field, so anything else the
	// display keeps on the same report goes back as it was.
	bool set(ULONG raw) {
		if (!isOpen()) return false;
		std::vector<BYTE> report(reportLen_, 0);
		report[0] = reportId_;
		if (!HidD_GetFeature(dev_, report.data(), reportLen_)) return false;
		if (HidP_SetUsageValue(HidP_Feature, kPageMonitor, link_, kUsageBrightness, raw, prep_,
		                       reinterpret_cast<PCHAR>(report.data()), reportLen_) != HIDP_STATUS_SUCCESS)
			return false;
		return HidD_SetFeature(dev_, report.data(), reportLen_) != FALSE;
	}

	// Windows speaks percent; the panel's range is linear, so percent -> raw -> percent is exact.
	int toPercent(ULONG raw) const {
		if (max_ <= min_ || raw <= min_) return 0;
		double p = (double)(raw - min_) * 100.0 / (double)(max_ - min_);
		return (int)std::lround(std::clamp(p, 0.0, 100.0));
	}
	ULONG fromPercent(int pct) const {
		pct = std::clamp(pct, 0, 100);
		return min_ + (ULONG)std::llround((double)(max_ - min_) * pct / 100.0);
	}
	ULONG minRaw() const { return min_; }
	ULONG maxRaw() const { return max_; }
	const std::wstring &path() const { return path_; }

  private:
	void tryOpen(const std::wstring &path) {
		HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		                       OPEN_EXISTING, 0, nullptr);
		if (h == INVALID_HANDLE_VALUE) return;
		PHIDP_PREPARSED_DATA prep = nullptr;
		HIDP_CAPS caps{};
		if (HidD_GetPreparsedData(h, &prep) && HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS &&
		    caps.NumberFeatureValueCaps > 0) {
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
					path_      = path;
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
	std::wstring         path_;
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
// How long a plan change waits for the service to act on it before the relay applies it.
// The service normally follows within 100 ms; a held MX Keys key repeats about every 140 ms.
constexpr ULONGLONG kPlanGraceMs = 150;

HANDLE                 g_stop = nullptr;   // manual reset, named: `sdb-relay stop` sets it
HANDLE                 g_plan = nullptr;   // auto reset: the plan brightness changed
std::atomic<long>      g_planPct{-1};      // last plan value seen; -1 until the first report
std::atomic<ULONGLONG> g_planTick{0};
std::atomic<bool>      g_connected{false};
bool                   g_raw = false;      // --raw: watch the plan setting, but only to log it

ULONG CALLBACK onPlanBrightness(PVOID, ULONG type, PVOID setting) {
	if (type != PBT_POWERSETTINGCHANGE || !setting) return 0;
	const auto *s = static_cast<const POWERBROADCAST_SETTING *>(setting);
	if (s->DataLength < sizeof(DWORD) || !IsEqualGUID(s->PowerSetting, kPlanBrightness)) return 0;
	long pct  = (long)std::min<DWORD>(*reinterpret_cast<const DWORD *>(s->Data), 100);
	long prev = g_planPct.exchange(pct);
	if (prev < 0 || pct == prev) return 0;   // the report on registering, or no change
	if (!g_connected.load()) return 0;       // without the driver Windows does not own the level
	g_planTick.store(GetTickCount64());
	SetEvent(g_plan);
	return 0;
}

/* ----------------------------------------------------------------- bridge */

// What Windows' monitor driver currently holds, read through the legacy \\.\LCD device. Only
// logged: on connect the panel is taken as the truth, as it is the thing the user sees.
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

	OVERLAPPED ov{};
	ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ov.hEvent) return false;
	DWORD got = 0;
	BOOL  ok  = DeviceIoControl(dev, IOCTL_SBPP_REPORT_LEVEL, &r, sizeof(r), nullptr, 0, &got, &ov);
	if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(dev, &ov, &got, TRUE);
	CloseHandle(ov.hEvent);
	return ok != FALSE;
}

// Writes a level to the panel. `level` is the relay's record of where the panel is.
// Returns false when the panel could not be written (it is closed, to be reopened).
bool apply(Panel &panel, int pct, int &level, const wchar_t *why) {
	pct = std::clamp(pct, 0, 100);
	if (pct == level) {
		logLine(L"%s: %d%% - panel already there", why, pct);
		return true;
	}
	ULONG raw = panel.fromPercent(pct);
	if (!panel.set(raw)) {
		DWORD err = GetLastError();
		// The display may have re-enumerated (sleep, replug): one fresh open, one retry.
		if (!panel.open() || !panel.set(raw)) {
			logLine(L"%s: %d%% - writing the panel failed (%lu, then %lu)", why, pct, err, GetLastError());
			panel.close();
			return false;
		}
	}
	logLine(L"%s: %d%% -> %d%% (raw %lu)", why, level, pct, raw);
	level = pct;
	setLevel(level);
	return true;
}

// One connected session: returns when the driver or the panel goes away, or on stop.
void session(HANDLE dev, Panel &panel) {
	ULONG raw = 0;
	if (!panel.get(&raw)) {
		logLine(L"reading the panel failed (%lu); reopening", GetLastError());
		panel.close();
		return;
	}
	int           level   = panel.toPercent(raw);
	unsigned long applied = 0;   // the driver restarts its sequence on every connect
	logLine(L"connected to the driver; panel at %d%% (raw %lu), Windows holds %d%%", level, raw, windowsLevel());
	if (!sendReport(dev, applied, level)) return;
	g_connected.store(true);
	setLevel(level);
	setLink(Link::Connected);

	OVERLAPPED ov{};
	ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ov.hEvent) return;

	SBPP_REQUEST req{};
	bool         waiting     = false;
	long         lastReqPct  = -1;   // last level the driver relayed, and when
	ULONGLONG    lastReqTick = 0;
	long         planPending = -1;   // a plan change waiting out its grace period
	ULONGLONG    planDue     = 0;
	ULONGLONG    nextHealth  = GetTickCount64() + 5000;

	auto onRequest = [&](DWORD got) -> bool {
		if (got < sizeof(SBPP_REQUEST) || req.Version != SBPP_BRIDGE_VERSION) return true;
		lastReqPct  = (long)req.Percent;
		lastReqTick = GetTickCount64();
		planPending = -1;   // the service acted on the plan change, with this level
		wchar_t why[32];
		swprintf_s(why, L"request %lu", req.Sequence);
		bool ok = apply(panel, (int)req.Percent, level, why);
		applied = req.Sequence;
		// Always report, so Windows reads the panel's real level even when the write failed.
		return sendReport(dev, applied, level) && ok;
	};

	for (;;) {
		if (!waiting) {
			ResetEvent(ov.hEvent);
			DWORD got = 0;
			if (DeviceIoControl(dev, IOCTL_SBPP_WAIT_REQUEST, nullptr, 0, &req, sizeof(req), &got, &ov)) {
				if (!onRequest(got)) break;   // a request was already waiting
				continue;
			}
			if (GetLastError() != ERROR_IO_PENDING) {
				logLine(L"the driver ended the session (%lu)", GetLastError());
				break;
			}
			waiting = true;
		}

		ULONGLONG now  = GetTickCount64();
		ULONGLONG wake = (planPending >= 0) ? planDue : nextHealth;
		DWORD     wait = (wake > now) ? (DWORD)(wake - now) : 0;
		HANDLE    hs[3] = {g_stop, ov.hEvent, g_plan};
		DWORD     w     = WaitForMultipleObjects(3, hs, FALSE, wait);

		if (w == WAIT_OBJECT_0) break;
		if (w == WAIT_OBJECT_0 + 1) {
			DWORD got = 0;
			waiting   = false;
			if (!GetOverlappedResult(dev, &ov, &got, FALSE)) {
				logLine(L"the driver ended the session (%lu)", GetLastError());
				break;
			}
			if (!onRequest(got)) break;
			continue;
		}
		if (w == WAIT_OBJECT_0 + 2) {
			long      pct  = g_planPct.load();
			ULONGLONG tick = g_planTick.load();
			// The same change the driver has just relayed: nothing more to do.
			if (pct == lastReqPct && tick - lastReqTick < kPlanGraceMs) continue;
			// A held key changes the plan faster than the grace period, and the service then
			// acts only on the last value. A newer change means the service has passed over
			// the pending one, so apply it now: the panel steps with the key instead of
			// jumping to the final level.
			if (planPending >= 0 && planPending != pct && planPending != level) {
				if (g_raw) {
					logLine(L"raw: plan change to %ld%% was skipped by the service - not applied", planPending);
				} else {
					bool ok = apply(panel, (int)planPending, level, L"plan change the service skipped");
					if (!sendReport(dev, applied, level) || !ok) break;
				}
			}
			logLine(L"plan setting now %ld%% (panel %d%%, last request %ld%%)", pct, level, lastReqPct);
			planPending = pct;
			planDue     = tick + kPlanGraceMs;
			continue;
		}
		if (w != WAIT_TIMEOUT) break;

		now = GetTickCount64();
		if (planPending >= 0 && now >= planDue) {
			long pct    = planPending;
			planPending = -1;
			if (pct != level && g_raw) {
				logLine(L"raw: plan change to %ld%% was dropped by the service - not applied (panel stays %d%%)", pct, level);
			} else if (pct != level) {
				// Not a driver request: `applied` stays, the report carries the new level.
				bool ok = apply(panel, (int)pct, level, L"plan change the service dropped");
				if (!sendReport(dev, applied, level) || !ok) break;
			}
			continue;
		}
		if (now >= nextHealth) {
			nextHealth = now + 5000;
			ULONG r    = 0;
			if (!panel.get(&r)) {
				logLine(L"the panel stopped answering (%lu); reopening", GetLastError());
				panel.close();
				break;
			}
		}
	}

	g_connected.store(false);
	setLink(Link::NoDriver);
	if (waiting) {
		CancelIoEx(dev, &ov);
		DWORD got = 0;
		GetOverlappedResult(dev, &ov, &got, TRUE);
	}
	CloseHandle(ov.hEvent);
}

bool stopped(DWORD waitMs) { return WaitForSingleObject(g_stop, waitMs) != WAIT_TIMEOUT; }

// The relay itself: reconnects to the panel and the driver until stop. Runs on its own thread.
void relayLoop() {
	Panel panel;
	bool  saidNoPanel = false, saidNoDriver = false;
	while (!stopped(0)) {
		if (!panel.isOpen() && !panel.open()) {
			if (!saidNoPanel) logLine(L"no Studio Display brightness control found; waiting for one");
			saidNoPanel = true;
			setLink(Link::NoPanel);
			stopped(3000);
			continue;
		}
		if (saidNoPanel) logLine(L"display found");
		saidNoPanel = false;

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
			stopped(3000);
			continue;
		}
		saidNoDriver = false;

		session(dev, panel);
		CloseHandle(dev);
		logLine(L"disconnected from the driver");
		stopped(2000);   // back off before reconnecting
	}
}

DWORD WINAPI relayThread(LPVOID) {
	relayLoop();
	HWND h = g_tray.load();   // `sdb-relay stop`: take the icon down with it
	if (h) PostMessageW(h, WM_CLOSE, 0, 0);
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
		rc      = PowerWriteACValueIndex(nullptr, scheme, &kVideoSubgroup, &kPlanBrightness, v);
		if (rc == ERROR_SUCCESS) rc = PowerWriteDCValueIndex(nullptr, scheme, &kVideoSubgroup, &kPlanBrightness, v);
		if (rc == ERROR_SUCCESS) rc = PowerSetActiveScheme(nullptr, scheme);
		LocalFree(scheme);
	}
	if (rc != ERROR_SUCCESS) logLine(L"tray: setting %d%% through the power plan failed (%lu)", pct, rc);
	return rc == ERROR_SUCCESS;
}

constexpr UINT kIconId = 1;
enum : UINT { kCmdSlider = 100, kCmdSettings, kCmdLog, kCmdRestart, kCmdQuit };

UINT  g_taskbarCreated = 0;   // Explorer restarted: the icon has to be added again
HICON g_iconLive = nullptr, g_iconWait = nullptr;
bool  g_restart  = false;

// A small sun, drawn here so the program needs no resource file. Amber and filled while the
// relay is connected to the driver; grey and hollow while it waits for the display or driver.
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
		return lvl >= 0 ? fmt(L"%d%% - connected%s", lvl, g_raw ? L" (raw mode)" : L"") : L"connected";
	case Link::NoPanel: return L"waiting for the Studio Display";
	case Link::NoDriver: return L"waiting for the brightness driver";
	default: return L"starting";
	}
}

void trayIcon(HWND wnd, DWORD action) {
	NOTIFYICONDATAW nid{};
	nid.cbSize           = sizeof(nid);
	nid.hWnd             = wnd;
	nid.uID              = kIconId;
	nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
	nid.uCallbackMessage = kMsgTray;
	nid.hIcon            = (Link)g_link.load() == Link::Connected ? g_iconLive : g_iconWait;
	std::wstring tip     = L"Studio Display brightness\n" + statusText();
	wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
	if (!Shell_NotifyIconW(action, &nid) && action == NIM_MODIFY) {
		trayIcon(wnd, NIM_ADD);   // the icon went away (Explorer restarted before we heard)
		return;
	}
	if (action == NIM_ADD) {
		nid.uVersion = NOTIFYICON_VERSION_4;
		Shell_NotifyIconW(NIM_SETVERSION, &nid);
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
	bool      timer   = false;
	ULONGLONG hiddenAt = 0;
} g_slider;

void sliderLabel(int pct) { SetWindowTextW(g_slider.label, fmt(L"Studio Display brightness  %d%%", pct).c_str()); }

void sliderFlush() {
	KillTimer(g_slider.wnd, 1);
	g_slider.timer = false;
	if (g_slider.pending >= 0 && g_slider.pending != g_slider.sent) {
		g_slider.sent = g_slider.pending;
		setWindowsBrightness(g_slider.pending);
	}
	g_slider.pending = -1;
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

	int pct = g_level.load();
	if (pct < 0) pct = windowsLevel();
	pct = std::clamp(pct, 0, 100);
	SendMessageW(g_slider.track, TBM_SETPOS, TRUE, pct);
	sliderLabel(pct);
	g_slider.pending = -1;
	g_slider.sent    = pct;
	ShowWindow(g_slider.wnd, SW_SHOW);
	SetForegroundWindow(g_slider.wnd);
	SetFocus(g_slider.track);
}

/* --- the icon's window and menu */

void showMenu(HWND wnd, POINT at) {
	HMENU m = CreatePopupMenu();
	if (!m) return;
	AppendMenuW(m, MF_STRING | MF_GRAYED, 0, statusText().c_str());
	AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(m, MF_STRING, kCmdSlider, L"&Brightness...");
	AppendMenuW(m, MF_STRING, kCmdSettings, L"&Display settings");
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
		makeIcons();
		trayIcon(wnd, NIM_ADD);
		return 0;
	}
	switch (msg) {
	case kMsgState: trayIcon(wnd, NIM_MODIFY); return 0;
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
	trayIcon(wnd, NIM_ADD);
	return wnd;
}

int run(bool tray) {
	HANDLE mutex = CreateMutexW(nullptr, TRUE, kInstanceMutex);
	if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
		print(L"A relay is already running.");
		return 1;
	}
	openLog();
	g_stop = CreateEventW(nullptr, TRUE, FALSE, kStopEvent);
	g_plan = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!g_stop || !g_plan) return 1;
	logLine(L"sdb-relay started (pid %lu)%s%s", GetCurrentProcessId(),
	        g_raw ? L", raw mode: plan changes are logged, never applied" : L"", tray ? L"" : L", no tray icon");

	HPOWERNOTIFY                       planNotify = nullptr;
	DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS sub{onPlanBrightness, nullptr};
	GUID                               planGuid = kPlanBrightness;
	DWORD rc = PowerSettingRegisterNotification(&planGuid, DEVICE_NOTIFY_CALLBACK, &sub, &planNotify);
	if (rc != ERROR_SUCCESS) logLine(L"watching the plan brightness failed (%lu); dropped key presses will stay dropped", rc);

	HWND   wnd    = tray ? createTray() : nullptr;
	HANDLE worker = CreateThread(nullptr, 0, relayThread, nullptr, 0, nullptr);
	if (!worker) {
		logLine(L"starting the relay thread failed (%lu)", GetLastError());
		if (wnd) DestroyWindow(wnd);
	} else if (wnd) {
		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	SetEvent(g_stop);   // the icon was closed: Quit or Restart
	if (worker) {
		WaitForSingleObject(worker, INFINITE);
		CloseHandle(worker);
	}

	if (planNotify) PowerSettingUnregisterNotification(planNotify);
	logLine(L"sdb-relay stopped");
	ReleaseMutex(mutex);
	CloseHandle(mutex);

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
			logLine(L"tray: starting the relay again failed (%lu)", GetLastError());
		}
	}
	return 0;
}

bool relayRunning() {
	HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kInstanceMutex);
	if (!m) return false;
	CloseHandle(m);
	return true;
}

int status() {
	Panel panel;
	if (panel.open()) {
		ULONG raw = 0;
		if (panel.get(&raw))
			print(L"panel   : %d%% (raw %lu, range %lu..%lu)", panel.toPercent(raw), raw, panel.minRaw(), panel.maxRaw());
		else
			print(L"panel   : found, but reading it failed (%lu)", GetLastError());
	} else {
		print(L"panel   : no Studio Display brightness control found");
	}
	print(L"windows : %d%%", windowsLevel());
	print(L"relay   : %s", relayRunning() ? L"running" : L"not running");
	HANDLE dev = CreateFileW(SBPP_BRIDGE_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	DWORD  err = GetLastError();
	if (dev != INVALID_HANDLE_VALUE) {
		CloseHandle(dev);
		print(L"driver  : present, no client connected");
	} else if (err == ERROR_FILE_NOT_FOUND) {
		print(L"driver  : not present");
	} else {
		print(L"driver  : present, a client is connected (%lu)", err);
	}
	return 0;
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
	panel.get(&back);
	print(L"set %d%% (raw %lu); panel now reads raw %lu (%d%%)", pct, raw, back, panel.toPercent(back));
	return 0;
}

int stopRelay() {
	HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEvent);
	if (!ev) {
		print(L"no relay is running");
		return 1;
	}
	SetEvent(ev);
	CloseHandle(ev);
	print(L"asked the relay to stop");
	return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
	// A windowless program: commands print only when a shell handed it somewhere to print.
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	if (out && out != INVALID_HANDLE_VALUE) g_out = out;

	int     argc = 0;
	LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	std::wstring cmd = L"run";
	std::wstring value;   // the first argument after the command
	bool         haveCmd = false;
	bool         tray    = true;
	for (int i = 1; argv && i < argc; ++i) {
		std::wstring a = argv[i];
		if (a == L"--raw") g_raw = true;
		else if (a == L"--no-tray") tray = false;
		else if (!haveCmd) { cmd = a; haveCmd = true; }
		else if (value.empty()) value = a;
	}
	int rc = 2;
	if (cmd == L"run") rc = run(tray);
	else if (cmd == L"status") rc = status();
	else if (cmd == L"stop") rc = stopRelay();
	else if (cmd == L"set" && !value.empty()) rc = setPanel(_wtoi(value.c_str()));
	else print(L"usage: sdb-relay [run [--raw] [--no-tray] | status | set <percent> | stop]");
	if (argv) LocalFree(argv);
	return rc;
}
