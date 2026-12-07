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
//   sdb-relay            run in the background (no window)
//   sdb-relay run --raw  the same, without the plan watch: only what the driver relays is
//                        written. Plan changes Windows never acts on are logged, not applied.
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
	if (waiting) {
		CancelIoEx(dev, &ov);
		DWORD got = 0;
		GetOverlappedResult(dev, &ov, &got, TRUE);
	}
	CloseHandle(ov.hEvent);
}

bool stopped(DWORD waitMs) { return WaitForSingleObject(g_stop, waitMs) != WAIT_TIMEOUT; }

int run() {
	HANDLE mutex = CreateMutexW(nullptr, TRUE, kInstanceMutex);
	if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
		print(L"A relay is already running.");
		return 1;
	}
	openLog();
	g_stop = CreateEventW(nullptr, TRUE, FALSE, kStopEvent);
	g_plan = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!g_stop || !g_plan) return 1;
	logLine(L"sdb-relay started (pid %lu)%s", GetCurrentProcessId(),
	        g_raw ? L", raw mode: plan changes are logged, never applied" : L"");

	HPOWERNOTIFY                       planNotify = nullptr;
	DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS sub{onPlanBrightness, nullptr};
	GUID                               planGuid = kPlanBrightness;
	DWORD rc = PowerSettingRegisterNotification(&planGuid, DEVICE_NOTIFY_CALLBACK, &sub, &planNotify);
	if (rc != ERROR_SUCCESS) logLine(L"watching the plan brightness failed (%lu); dropped key presses will stay dropped", rc);

	Panel panel;
	bool  saidNoPanel = false, saidNoDriver = false;
	while (!stopped(0)) {
		if (!panel.isOpen() && !panel.open()) {
			if (!saidNoPanel) logLine(L"no Studio Display brightness control found; waiting for one");
			saidNoPanel = true;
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
			stopped(3000);
			continue;
		}
		saidNoDriver = false;

		session(dev, panel);
		CloseHandle(dev);
		logLine(L"disconnected from the driver");
		stopped(2000);   // back off before reconnecting
	}

	if (planNotify) PowerSettingUnregisterNotification(planNotify);
	logLine(L"sdb-relay stopped");
	ReleaseMutex(mutex);
	CloseHandle(mutex);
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
	for (int i = 1; argv && i < argc; ++i) {
		std::wstring a = argv[i];
		if (a == L"--raw") g_raw = true;
		else if (!haveCmd) { cmd = a; haveCmd = true; }
		else if (value.empty()) value = a;
	}
	int rc = 2;
	if (cmd == L"run") rc = run();
	else if (cmd == L"status") rc = status();
	else if (cmd == L"stop") rc = stopRelay();
	else if (cmd == L"set" && !value.empty()) rc = setPanel(_wtoi(value.c_str()));
	else print(L"usage: sdb-relay [run [--raw] | status | set <percent> | stop]");
	if (argv) LocalFree(argv);
	return rc;
}
