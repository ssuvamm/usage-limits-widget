// Always-on-top widget showing Claude and Antigravity usage limits.
// Plain Win32 so it idles at a few megabytes and no CPU. Build with build.ps1.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <wincred.h>
#include <winhttp.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------------------------------------------------------- JSON

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    double number = 0;
    std::string text;
    std::vector<std::string> keys;  // objects only, parallel to items
    std::vector<Json> items;        // array elements or object values

    const Json& operator[](const char* key) const {
        static const Json none;
        for (size_t i = 0; i < keys.size(); i++)
            if (keys[i] == key) return items[i];
        return none;
    }
    bool has() const { return type != Null; }
};

class JsonParser {
    const char* at;
    const char* end;
    int depth = 0;

    void space() { while (at < end && (unsigned char)*at <= ' ') at++; }
    char peek() { space(); if (at >= end) throw std::runtime_error("Truncated JSON."); return *at; }
    void expect(char c) { if (peek() != c) throw std::runtime_error("Malformed JSON."); at++; }

    unsigned hex4() {
        if (end - at < 4) throw std::runtime_error("Malformed JSON.");
        unsigned code = 0;
        for (int i = 0; i < 4; i++) {
            char c = *at++;
            code = code * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        return code;
    }

    static void utf8(std::string& out, unsigned code) {
        if (code < 0x80) out += (char)code;
        else if (code < 0x800) { out += (char)(0xC0 | code >> 6); out += (char)(0x80 | (code & 63)); }
        else if (code < 0x10000) {
            out += (char)(0xE0 | code >> 12); out += (char)(0x80 | (code >> 6 & 63)); out += (char)(0x80 | (code & 63));
        } else {
            out += (char)(0xF0 | code >> 18); out += (char)(0x80 | (code >> 12 & 63));
            out += (char)(0x80 | (code >> 6 & 63)); out += (char)(0x80 | (code & 63));
        }
    }

    std::string string() {
        expect('"');
        std::string out;
        while (at < end && *at != '"') {
            char c = *at++;
            if (c != '\\') { out += c; continue; }
            if (at >= end) break;
            char e = *at++;
            if (e == 'n') out += '\n';
            else if (e == 't') out += '\t';
            else if (e == 'r') out += '\r';
            else if (e == 'b') out += '\b';
            else if (e == 'f') out += '\f';
            else if (e == 'u') {
                unsigned code = hex4();
                if (code >= 0xD800 && code < 0xDC00 && end - at >= 6 && at[0] == '\\') {
                    at += 2;
                    code = 0x10000 + ((code - 0xD800) << 10) + (hex4() - 0xDC00);
                }
                utf8(out, code);
            } else out += e;
        }
        expect('"');
        return out;
    }

    Json value() {
        if (++depth > 64) throw std::runtime_error("JSON nested too deeply.");
        Json node;
        char c = peek();
        if (c == '{' || c == '[') {
            node.type = c == '{' ? Json::Object : Json::Array;
            char close = c == '{' ? '}' : ']';
            at++;
            while (peek() != close) {
                if (node.type == Json::Object) { node.keys.push_back(string()); expect(':'); }
                node.items.push_back(value());
                if (peek() == ',') at++;
            }
            at++;
        } else if (c == '"') {
            node.type = Json::String;
            node.text = string();
        } else if (c == 't' || c == 'f' || c == 'n') {
            node.type = c == 'n' ? Json::Null : Json::Bool;
            node.number = c == 't';
            at += c == 'f' ? 5 : 4;
        } else {
            char* stop = nullptr;
            node.type = Json::Number;
            node.number = strtod(at, &stop);
            if (stop == at) throw std::runtime_error("Malformed JSON.");
            at = stop;
        }
        depth--;
        return node;
    }

public:
    static Json parse(const std::string& source) {
        JsonParser parser;
        parser.at = source.c_str();
        parser.end = parser.at + source.size();
        return parser.value();
    }
};

// ---------------------------------------------------------------- helpers

static std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}

static std::wstring env(const wchar_t* name) {
    const wchar_t* value = _wgetenv(name);
    return value ? value : L"";
}

static std::string readFile(const std::wstring& path) {
    FILE* file = _wfopen(path.c_str(), L"rb");
    if (!file) throw std::runtime_error("File not found.");
    std::string out;
    char buffer[8192];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, file)) > 0) out.append(buffer, n);
    fclose(file);
    return out;
}

static double now() { return (double)_time64(nullptr); }

// "2026-12-29T14:57:55.98+05:30" or "...Z" to Unix seconds; 0 when absent.
static double parseTime(const Json& node) {
    if (node.type != Json::String) return 0;
    tm parts = {};
    double seconds = 0;
    int used = 0;
    if (sscanf(node.text.c_str(), "%d-%d-%dT%d:%d:%lf%n", &parts.tm_year, &parts.tm_mon, &parts.tm_mday,
               &parts.tm_hour, &parts.tm_min, &seconds, &used) != 6) return 0;
    parts.tm_year -= 1900;
    parts.tm_mon -= 1;
    double time = (double)_mkgmtime64(&parts) + seconds;
    int hours = 0, minutes = 0;
    char sign = 0;
    if (sscanf(node.text.c_str() + used, "%c%d:%d", &sign, &hours, &minutes) == 3)
        time -= (sign == '-' ? -1 : 1) * (hours * 3600 + minutes * 60);
    return time;
}

// ---------------------------------------------------------------- providers

struct Limit {
    bool known = false;
    double left = 0;      // percent remaining
    double resetsAt = 0;  // Unix seconds, 0 when the window has not started
    double duration = 0;  // seconds
};

struct Provider {
    std::wstring name;
    Limit session, weekly;
    double checkedAt = 0;
    std::wstring problem;  // empty when the data is current
    std::wstring extra;    // further limits, for the tooltip
};

static const double FIVE_HOURS = 5 * 3600.0, WEEK = 7 * 86400.0;

static std::string http(const wchar_t* host, const wchar_t* path, const wchar_t* agent,
                        const std::wstring& headers, const std::string& body) {
    struct Handle {
        HINTERNET h;
        ~Handle() { if (h) WinHttpCloseHandle(h); }
    };
    Handle session{WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0)};
    if (!session.h) throw std::runtime_error("Could not start the network request.");
    WinHttpSetTimeouts(session.h, 15000, 15000, 15000, 15000);
    Handle connection{WinHttpConnect(session.h, host, INTERNET_DEFAULT_HTTPS_PORT, 0)};
    Handle request{connection.h ? WinHttpOpenRequest(connection.h, body.empty() ? L"GET" : L"POST", path, nullptr,
                                                     nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr};
    if (!request.h
        || !WinHttpSendRequest(request.h, headers.c_str(), (DWORD)-1L, (void*)body.data(), (DWORD)body.size(),
                               (DWORD)body.size(), 0)
        || !WinHttpReceiveResponse(request.h, nullptr))
        throw std::runtime_error("Could not reach the server (error " + std::to_string(GetLastError()) + ").");

    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size,
                        nullptr);
    if (status != 200) throw std::runtime_error("The server answered " + std::to_string(status) + ".");

    std::string out;
    char buffer[8192];
    DWORD got = 0;
    while (WinHttpReadData(request.h, buffer, sizeof buffer, &got) && got) out.append(buffer, got);
    return out;
}

// Reads the Claude Code sign-in but never refreshes it: rotating the refresh
// token here would sign Claude Code out.
static Provider claudeLive() {
    std::wstring folder = env(L"CLAUDE_CONFIG_DIR");
    if (folder.empty()) folder = env(L"USERPROFILE") + L"\\.claude";
    Json file = JsonParser::parse(readFile(folder + L"\\.credentials.json"));
    const Json& login = file["claudeAiOauth"];
    if (login["expiresAt"].number / 1000 <= now())
        throw std::runtime_error("Claude sign-in expired. Use Claude Code once to renew it.");

    Json body = JsonParser::parse(http(L"api.anthropic.com", L"/api/oauth/usage", L"claude-code/2.1.273",
        L"Authorization: Bearer " + wide(login["accessToken"].text) + L"\r\nanthropic-beta: oauth-2025-04-20\r\n", ""));

    Provider result;
    result.name = L"Claude";
    result.checkedAt = now();
    auto window = [](const Json& node, double duration) {
        Limit limit;
        if (!node["utilization"].has()) return limit;
        limit.known = true;
        limit.left = 100 - node["utilization"].number;
        limit.resetsAt = parseTime(node["resets_at"]);
        limit.duration = duration;
        return limit;
    };
    result.session = window(body["five_hour"], FIVE_HOURS);
    result.weekly = window(body["seven_day"], WEEK);
    if (!result.session.known && !result.weekly.known) throw std::runtime_error("Claude returned no limit data.");
    for (const Json& item : body["limits"].items) {
        const Json& model = item["scope"]["model"]["display_name"];
        if (model.type == Json::String)
            result.extra += L"  Weekly " + wide(model.text) + L": "
                          + std::to_wstring(llround(100 - item["percent"].number)) + L"% left\n";
    }
    return result;
}

// The API and `agy usage --json` return the same shape with different spellings.
static Provider antigravityGroups(const Json& groups, const char* fractionKey, const char* resetKey,
                                  const char* nameKey) {
    Provider result;
    result.name = L"Antigravity";
    result.checkedAt = now();
    for (const Json& group : groups.items) {
        Limit session, weekly;
        for (const Json& bucket : group["buckets"].items) {
            Limit limit;
            // A used-up bucket can omit the fraction, because zero is left out.
            if (!bucket[fractionKey].has() && !bucket[resetKey].has()) continue;
            bool isWeekly = bucket["window"].text == "weekly";
            limit.known = true;
            limit.left = bucket[fractionKey].number * 100;
            limit.resetsAt = parseTime(bucket[resetKey]);
            limit.duration = isWeekly ? WEEK : FIVE_HOURS;
            (isWeekly ? weekly : session) = limit;
        }
        // The first group (Gemini) gets the bars; any others go in the tooltip.
        if (!result.session.known && !result.weekly.known) {
            result.session = session;
            result.weekly = weekly;
        } else {
            std::wstring label = L"  " + wide(group[nameKey].text);
            if (session.known) result.extra += label + L" session: " + std::to_wstring(llround(session.left)) + L"% left\n";
            if (weekly.known) result.extra += label + L" weekly: " + std::to_wstring(llround(weekly.left)) + L"% left\n";
        }
    }
    if (!result.session.known && !result.weekly.known)
        throw std::runtime_error("No quota data. Check that agy is signed in.");
    return result;
}

// One small request using the sign-in agy keeps in Windows Credential Manager.
static Provider antigravityApi() {
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(L"gemini:antigravity", CRED_TYPE_GENERIC, 0, &credential))
        throw std::runtime_error("No Antigravity sign-in found.");
    std::string stored((const char*)credential->CredentialBlob, credential->CredentialBlobSize);
    CredFree(credential);

    Json file = JsonParser::parse(stored);
    const Json& token = file["token"];
    if (parseTime(token["expiry"]) <= now() + 60) throw std::runtime_error("Antigravity sign-in needs renewing.");

    const wchar_t* host = L"daily-cloudcode-pa.googleapis.com";
    const wchar_t* agent = L"antigravity/1.6.5 windows/amd64";
    std::wstring headers = L"Authorization: Bearer " + wide(token["access_token"].text)
                         + L"\r\nContent-Type: application/json\r\n";
    static std::string project;  // only the worker thread touches it
    if (project.empty())
        project = JsonParser::parse(http(host, L"/v1internal:loadCodeAssist", agent, headers,
            "{\"metadata\":{\"ideType\":\"ANTIGRAVITY\"}}"))["cloudaicompanionProject"].text;
    if (project.empty() || project.find_first_of("\"\\") != std::string::npos)
        throw std::runtime_error("Antigravity reported no project.");

    try {
        Json body = JsonParser::parse(http(host, L"/v1internal:retrieveUserQuotaSummary", agent, headers,
                                           "{\"project\":\"" + project + "\"}"));
        return antigravityGroups(body["groups"], "remainingFraction", "resetTime", "displayName");
    } catch (...) {
        project.clear();  // it may belong to a previously signed-in account
        throw;
    }
}

// Heavy (a couple of hundred megabytes for a few seconds), so only a fallback.
// Running it also renews the sign-in, which makes the next requests cheap again.
static Provider antigravityCommand() {
    std::wstring exe = env(L"LOCALAPPDATA") + L"\\agy\\bin\\agy.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) exe = L"agy.exe";
    std::wstring temp = env(L"TEMP");
    std::wstring output = temp + L"\\usage-widget-agy.json";
    std::wstring command = L"\"" + exe + L"\" --log-file \"" + temp + L"\\usage-widget-agy.log\" usage --json";
    SetEnvironmentVariableW(L"AGY_CLI_DISABLE_AUTO_UPDATE", L"true");

    // Output goes to a file so a child that agy leaves behind cannot stall us.
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, nullptr, TRUE};
    HANDLE out = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, 0, nullptr);
    HANDLE none = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                              OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW start = {sizeof start};
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = start.hStdError = none;
    start.hStdOutput = out;
    PROCESS_INFORMATION process = {};
    BOOL started = CreateProcessW(nullptr, &command[0], nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &start, &process);
    CloseHandle(out);
    CloseHandle(none);
    if (!started) throw std::runtime_error("agy was not found.");
    bool finished = WaitForSingleObject(process.hProcess, 60000) == WAIT_OBJECT_0;
    if (!finished) TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!finished) throw std::runtime_error("agy did not answer within 60 seconds.");

    Json body = JsonParser::parse(readFile(output));
    DeleteFileW(output.c_str());
    return antigravityGroups(body["command"]["data"]["groups"], "remaining_fraction", "reset_time", "name");
}

// The copy T3 Code keeps of the same numbers.
static Provider t3Cache(const wchar_t* name, const wchar_t* file, const std::wstring& problem) {
    Provider result;
    result.name = name;
    result.problem = problem;
    try {
        Json root = JsonParser::parse(readFile(env(L"USERPROFILE") + L"\\.t3\\caches\\" + file));
        const Json& limits = root["usageLimits"];
        result.checkedAt = parseTime(limits["checkedAt"]);
        for (const Json& window : limits["windows"].items) {
            Limit limit;
            limit.known = true;
            limit.left = 100 - window["usedPercent"].number;
            limit.resetsAt = parseTime(window["resetsAt"]);
            limit.duration = window["windowDurationMins"].number * 60;
            // A window that already reset says nothing about the current one.
            if (limit.resetsAt && limit.resetsAt < now()) continue;
            if (window["kind"].text == "session" && !result.session.known) result.session = limit;
            else if (window["kind"].text == "weekly" && !result.weekly.known) result.weekly = limit;
        }
    } catch (const std::exception& error) {
        result.problem += L" (no T3 Code copy either: " + wide(error.what()) + L")";
    }
    return result;
}

static Provider fetchClaude() {
    try {
        return claudeLive();
    } catch (const std::exception& error) {
        return t3Cache(L"Claude", L"claudeAgent.json", wide(error.what()));
    }
}

// Cheapest source first: the API, then a recent T3 copy, then running agy.
static Provider fetchAntigravity(double maxAge) {
    std::wstring problem;
    try {
        return antigravityApi();
    } catch (const std::exception& error) {
        problem = wide(error.what());
    }
    Provider cached = t3Cache(L"Antigravity", L"antigravity.json", problem);
    if ((cached.session.known || cached.weekly.known) && now() - cached.checkedAt <= maxAge) {
        cached.problem.clear();
        return cached;
    }
    static ULONGLONG lastRun = 0;  // only the worker thread touches it
    if (lastRun && GetTickCount64() - lastRun < 15 * 60 * 1000) return cached;
    lastRun = GetTickCount64();
    try {
        return antigravityCommand();
    } catch (const std::exception& error) {
        cached.problem = wide(error.what());
        return cached;
    }
}

// ---------------------------------------------------------------- settings

struct Settings {
    double refreshMinutes = 5;
    bool placed = false;
    int x = 0, y = 0;
    double barWidth = 120, barHeight = 16;
};

static double clampWidth(double v) { return std::max(60.0, std::min(400.0, v)); }
static double clampHeight(double v) { return std::max(12.0, std::min(24.0, v)); }

static std::wstring settingsFolder() { return env(L"APPDATA") + L"\\UsageWidget"; }

static Settings loadSettings() {
    Settings s;
    std::wstring path = settingsFolder() + L"\\config.json";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return s;
    try {
        Json map = JsonParser::parse(readFile(path));
        if (map["refreshMinutes"].has()) s.refreshMinutes = std::max(1.0, map["refreshMinutes"].number);
        if (map["x"].has() && map["y"].has()) {
            s.placed = true;
            s.x = (int)map["x"].number;
            s.y = (int)map["y"].number;
        }
        if (map["barWidth"].has()) s.barWidth = clampWidth(map["barWidth"].number);
        if (map["barHeight"].has()) s.barHeight = clampHeight(map["barHeight"].number);
    } catch (const std::exception& error) {
        MessageBoxW(nullptr, (L"Could not read " + path + L", using defaults.\n\n" + wide(error.what())).c_str(),
                    L"Usage Widget", MB_ICONWARNING);
    }
    return s;
}

static void saveSettings(const Settings& s) {
    CreateDirectoryW(settingsFolder().c_str(), nullptr);
    FILE* file = _wfopen((settingsFolder() + L"\\config.json").c_str(), L"wb");
    if (!file) return;
    std::string x = s.placed ? std::to_string(s.x) : "null", y = s.placed ? std::to_string(s.y) : "null";
    fprintf(file, "{\"refreshMinutes\":%g,\"x\":%s,\"y\":%s,\"barWidth\":%g,\"barHeight\":%g}",
            s.refreshMinutes, x.c_str(), y.c_str(), s.barWidth, s.barHeight);
    fclose(file);
}

// ---------------------------------------------------------------- window

enum { WM_APP_TRAY = WM_APP + 1, WM_APP_RESULT, WM_APP_DONE };
enum { TIMER_TICK = 1, TIMER_TOP, TIMER_RAISE, TIMER_OUTSIDE };
enum { CMD_REFRESH = 1, CMD_SHOW, CMD_STARTUP, CMD_RESET, CMD_EXIT, CMD_EVERY = 100 };
enum Zone { ZONE_PANEL, ZONE_GRIP, ZONE_BUTTON };
enum Press { PRESS_NONE, PRESS_MOVE, PRESS_RESIZE, PRESS_BUTTON };

static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const double EVERY[] = {1, 2, 5, 10, 15, 30};

static HWND window, tooltip;
static Settings settings;
static Provider providers[2];
static double scaling = 1;  // pixels per 96-dpi unit
static RECT gripZone, buttonZone;
static Press press = PRESS_NONE;
static bool hover, refreshing, menuOpen;
static ULONGLONG lastRefresh;
static POINT pressCursor;
static RECT pressWindow;
static double pressWidth;
static NOTIFYICONDATAW tray;
static UINT taskbarCreated;

static std::wstring countdown(double resetsAt) {
    long long left = (long long)(resetsAt - now());
    if (left <= 0) return L"now";
    if (left >= 86400) return std::to_wstring(left / 86400) + L"d " + std::to_wstring(left % 86400 / 3600) + L"h";
    if (left >= 3600) return std::to_wstring(left / 3600) + L"h " + std::to_wstring(left % 3600 / 60) + L"m";
    return std::to_wstring(std::max(1LL, left / 60)) + L"m";
}

static std::wstring percent(const Limit& limit) {
    return limit.known ? std::to_wstring(llround(limit.left)) + L"%" : L"?";
}

static std::wstring localTime(double time) {
    __time64_t stamp = (__time64_t)time;
    tm parts = {};
    _localtime64_s(&parts, &stamp);
    wchar_t text[64];
    wcsftime(text, 64, L"%a %d %b %H:%M", &parts);
    return text;
}

static std::wstring details() {
    std::wstring text;
    for (const Provider& p : providers) {
        text += p.name + L"\n";
        const Limit* limits[] = {&p.session, &p.weekly};
        for (int i = 0; i < 2; i++) {
            if (!limits[i]->known) continue;
            text += std::wstring(i ? L"  Weekly: " : L"  Session: ") + percent(*limits[i]) + L" left";
            if (limits[i]->resetsAt) text += L", resets " + localTime(limits[i]->resetsAt);
            text += L"\n";
        }
        text += p.extra;
        if (p.checkedAt) text += L"  Checked " + localTime(p.checkedAt) + L"\n";
        if (!p.problem.empty()) text += L"  Not live: " + p.problem + L"\n";
    }
    return text + L"Drag to move · right edge to resize · Ctrl+scroll for height · right-click for options";
}

// ---------------------------------------------------------------- drawing

using Gdiplus::REAL;

static const Gdiplus::ARGB PANEL = 0xF217212B, EDGE = 0xFF2C3B4A, TEXT = 0xFFF2F5F8, MUTED = 0xFF9AA7B4,
                           WARN = 0xFFF0B44C, CLAUDE_FILL = 0xFF7A5750, ANTIGRAVITY_FILL = 0xFF565D8C,
                           HATCH_BACK = 0xFF223040, HATCH_LINE = 0xFF34465A;

static void rounded(Gdiplus::GraphicsPath& path, REAL x, REAL y, REAL w, REAL h, REAL r) {
    REAL d = std::min(r * 2, std::max(1.0f, std::min(w, h)));
    path.AddArc(x, y, d, d, 180, 90);
    path.AddArc(x + w - d, y, d, d, 270, 90);
    path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    path.AddArc(x, y + h - d, d, d, 90, 90);
    path.CloseFigure();
}

static void box(Gdiplus::Graphics& g, const Gdiplus::Brush& fill, REAL x, REAL y, REAL w, REAL h, REAL r) {
    Gdiplus::GraphicsPath path;
    rounded(path, x, y, w, h, r);
    g.FillPath(&fill, &path);
}

static void panelBox(Gdiplus::Graphics& g, Gdiplus::ARGB fill, REAL x, REAL w, REAL h) {
    Gdiplus::GraphicsPath path;
    rounded(path, x + 0.5f, 0.5f, w - 1, h - 1, 7);
    Gdiplus::SolidBrush brush{Gdiplus::Color(fill)};
    Gdiplus::Pen pen(Gdiplus::Color(EDGE), 1);
    g.FillPath(&brush, &path);
    g.DrawPath(&pen, &path);
}

static void text(Gdiplus::Graphics& g, const std::wstring& value, const wchar_t* family, REAL size, int style,
                 Gdiplus::ARGB color, REAL x, REAL y, REAL w, REAL h, bool centered = false) {
    Gdiplus::Font font(family, size, style, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
    format.SetFormatFlags(format.GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    if (centered) format.SetAlignment(Gdiplus::StringAlignmentCenter);
    Gdiplus::SolidBrush brush{Gdiplus::Color(color)};
    g.DrawString(value.c_str(), -1, &font, Gdiplus::RectF(x, y, w, h), &format, &brush);
}

static void bar(Gdiplus::Graphics& g, const Limit& limit, Gdiplus::ARGB color, REAL x, REAL y, REAL size) {
    REAL width = (REAL)settings.barWidth, height = (REAL)settings.barHeight;
    Gdiplus::HatchBrush hatch(Gdiplus::HatchStyleBackwardDiagonal, Gdiplus::Color(HATCH_LINE),
                              Gdiplus::Color(HATCH_BACK));
    box(g, hatch, x, y, width, height, 3);
    if (!limit.known) {
        text(g, refreshing ? L"loading…" : L"no data", L"Segoe UI", size, 0, MUTED, x + 5, y, width - 5, height);
        return;
    }
    double left = std::max(0.0, std::min(100.0, limit.left));
    if (left > 0) {
        Gdiplus::SolidBrush fill{Gdiplus::Color(color)};
        box(g, fill, x, y, (REAL)(width * left / 100), height, 3);
    }
    // White tick: share of the window's time still to run. A fill that ends
    // left of it means the limit is being used faster than it lasts.
    if (limit.resetsAt && limit.duration > 0) {
        double time = std::max(0.0, std::min(1.0, (limit.resetsAt - now()) / limit.duration));
        Gdiplus::SolidBrush white{Gdiplus::Color(TEXT)};
        g.FillRectangle(&white, x + (REAL)((width - 2) * time), y, 2.0f, height);
    }
    text(g, percent(limit), L"Segoe UI", size, Gdiplus::FontStyleBold, TEXT, x + 5, y, width - 5, height);
}

// Draws the whole widget into a bitmap and hands it to Windows. Nothing is kept
// between paints, so an idle widget holds no drawing buffers.
static void paint() {
    REAL barHeight = (REAL)settings.barHeight, barWidth = (REAL)settings.barWidth;
    REAL size = (REAL)llround(barHeight * 0.69), k = size / 11;
    REAL rowHeight = barHeight + 4, height = rowHeight * 2 + 6;
    REAL reset = 4 + 55 * k, cell = barWidth + reset;
    REAL panel = 9 + 68 * k + 16 * k + cell + 8 + 16 * k + cell + 8 + 1;
    REAL total = panel + 4 + 28;
    int pixelWidth = (int)ceil(total * scaling), pixelHeight = (int)ceil(height * scaling);

    gripZone = {(LONG)((panel - 9) * scaling), 0, (LONG)(panel * scaling), pixelHeight};
    buttonZone = {(LONG)((panel + 4) * scaling), 0, pixelWidth, pixelHeight};

    BITMAPINFO info = {};
    info.bmiHeader = {sizeof info.bmiHeader, pixelWidth, -pixelHeight, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP surface = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ previous = SelectObject(memory, surface);
    {
        Gdiplus::Bitmap bitmap(pixelWidth, pixelHeight, pixelWidth * 4, PixelFormat32bppPARGB, (BYTE*)bits);
        Gdiplus::Graphics g(&bitmap);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.ScaleTransform((REAL)scaling, (REAL)scaling);

        panelBox(g, PANEL, 0, panel, height);
        for (int row = 0; row < 2; row++) {
            const Provider& p = providers[row];
            Gdiplus::ARGB fill = row ? ANTIGRAVITY_FILL : CLAUDE_FILL;
            REAL y = 3 + row * rowHeight, barY = y + 2, x = 9;
            text(g, p.name, L"Segoe UI Semibold", size, 0, p.problem.empty() ? TEXT : WARN, x, y, 68 * k, rowHeight);
            x += 68 * k;
            const Limit* limits[] = {&p.session, &p.weekly};
            for (int column = 0; column < 2; column++) {
                if (column) x += 8;
                text(g, column ? L"7d" : L"5h", L"Segoe UI", size, 0, MUTED, x, y, 16 * k, rowHeight);
                x += 16 * k;
                bar(g, *limits[column], fill, x, barY, size);
                x += barWidth + 4;
                if (limits[column]->known && limits[column]->resetsAt) {
                    text(g, L"↻", L"Segoe UI Symbol", size, 0, MUTED, x, y, 12 * k, rowHeight);
                    text(g, countdown(limits[column]->resetsAt), L"Segoe UI", size, 0, MUTED, x + 11 * k, y, 44 * k,
                         rowHeight);
                }
                x += 55 * k;
            }
        }
        Gdiplus::SolidBrush edge{Gdiplus::Color(EDGE)};
        box(g, edge, panel - 6, height / 2 - 9, 2, 18, 1);

        panelBox(g, hover || refreshing ? EDGE : PANEL, panel + 4, 28, height);
        text(g, L"\uE72C", L"Segoe MDL2 Assets", 13, 0, refreshing ? MUTED : TEXT, panel + 4, 0, 28, height, true);
    }

    RECT at;
    GetWindowRect(window, &at);
    POINT position = {at.left, at.top}, origin = {0, 0};
    SIZE extent = {pixelWidth, pixelHeight};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(window, screen, &position, &extent, memory, &origin, 0, &blend, ULW_ALPHA);

    SelectObject(memory, previous);
    DeleteObject(surface);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
}

static HICON trayPicture() {
    Gdiplus::Bitmap bitmap(32, 32, PixelFormat32bppARGB);
    HICON icon = nullptr;
    {
        Gdiplus::Graphics g(&bitmap);
        Gdiplus::SolidBrush back(Gdiplus::Color(0xFF17212B)), claude(Gdiplus::Color(0xFFD97757)),
            antigravity(Gdiplus::Color(0xFF6E80E6));
        g.FillRectangle(&back, 0, 0, 32, 32);
        g.FillRectangle(&claude, 3, 6, 19, 8);
        g.FillRectangle(&antigravity, 3, 18, 26, 8);
    }
    bitmap.GetHICON(&icon);
    return icon;
}

// ---------------------------------------------------------------- behaviour

// The tooltip and tray text follow the data, not the paint tick.
static void describe() {
    static std::wstring tip;
    tip = details();
    TOOLINFOW tool = {TTTOOLINFOW_V1_SIZE};
    tool.hwnd = window;
    tool.uId = 1;
    tool.lpszText = &tip[0];
    SendMessageW(tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&tool);

    std::wstring summary;
    for (const Provider& p : providers)
        summary += p.name + L" 5h " + percent(p.session) + L", 7d " + percent(p.weekly) + L"\n";
    if (!summary.empty()) summary.pop_back();
    if (summary != tray.szTip) {
        wcsncpy(tray.szTip, summary.c_str(), 127);
        Shell_NotifyIconW(NIM_MODIFY, &tray);
    }
}

static void placeTooltips() {
    RECT client;
    GetClientRect(window, &client);
    RECT panel = {0, 0, gripZone.left, client.bottom};
    const RECT* areas[] = {&panel, &gripZone, &buttonZone};
    for (UINT_PTR id = 1; id <= 3; id++) {
        TOOLINFOW tool = {TTTOOLINFOW_V1_SIZE};
        tool.hwnd = window;
        tool.uId = id;
        tool.rect = *areas[id - 1];
        SendMessageW(tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&tool);
    }
}

static void redraw() {
    paint();
    describe();
    placeTooltips();
}

static DWORD WINAPI worker(void* maxAge) {
    double age = (double)(UINT_PTR)maxAge;
    PostMessageW(window, WM_APP_RESULT, 0, (LPARAM) new Provider(fetchClaude()));
    PostMessageW(window, WM_APP_RESULT, 1, (LPARAM) new Provider(fetchAntigravity(age)));
    PostMessageW(window, WM_APP_DONE, 0, 0);
    return 0;
}

static void refresh() {
    if (refreshing) return;
    UINT_PTR maxAge = (UINT_PTR)(std::max(10.0, settings.refreshMinutes) * 60);
    HANDLE thread = CreateThread(nullptr, 0, worker, (void*)maxAge, 0, nullptr);
    if (!thread) return;
    CloseHandle(thread);
    refreshing = true;
    lastRefresh = GetTickCount64();
    redraw();
}

static void raise() {
    if (press == PRESS_NONE && !menuOpen && IsWindowVisible(window))
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void CALLBACK foregroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    raise();
    // The taskbar can lift itself just after becoming active.
    SetTimer(window, TIMER_RAISE, 250, nullptr);
}

static void moveTo(int x, int y) {
    SetWindowPos(window, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// Saved spot if it is still on a screen, otherwise the left end of the taskbar.
static void place() {
    scaling = GetDpiForWindow(window) / 96.0;
    paint();
    RECT own;
    GetWindowRect(window, &own);
    int width = own.right - own.left, height = own.bottom - own.top;
    RECT saved = {settings.x, settings.y, settings.x + width, settings.y + height}, taskbar;
    if (settings.placed && MonitorFromRect(&saved, MONITOR_DEFAULTTONULL))
        moveTo(saved.left, saved.top);
    else if (GetWindowRect(FindWindowW(L"Shell_TrayWnd", nullptr), &taskbar))
        moveTo(taskbar.left + 6, std::min(taskbar.bottom - height,
                                          taskbar.top + (taskbar.bottom - taskbar.top - height) / 2));
    redraw();
}

static bool startsWithWindows() {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"UsageWidget", RRF_RT_REG_SZ, nullptr, nullptr, nullptr)
           == ERROR_SUCCESS;
}

static void toggleStartup() {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr)) return;
    if (startsWithWindows()) {
        RegDeleteValueW(key, L"UsageWidget");
    } else {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring quoted = L"\"" + std::wstring(path) + L"\"";
        RegSetValueExW(key, L"UsageWidget", 0, REG_SZ, (const BYTE*)quoted.c_str(),
                       (DWORD)((quoted.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(key);
}

static void toggleShown() {
    ShowWindow(window, IsWindowVisible(window) ? SW_HIDE : SW_SHOWNOACTIVATE);
    raise();
}

static void command(int id) {
    if (id == CMD_REFRESH) refresh();
    else if (id == CMD_SHOW) toggleShown();
    else if (id == CMD_STARTUP) toggleStartup();
    else if (id == CMD_EXIT) DestroyWindow(window);
    else if (id == CMD_RESET) {
        double every = settings.refreshMinutes;
        settings = Settings();
        settings.refreshMinutes = every;
        saveSettings(settings);
        place();
    } else if (id >= CMD_EVERY && id < CMD_EVERY + 6) {
        settings.refreshMinutes = EVERY[id - CMD_EVERY];
        saveSettings(settings);
    }
}

static void openMenu() {
    HMENU menu = CreatePopupMenu(), every = CreatePopupMenu();
    for (int i = 0; i < 6; i++)
        AppendMenuW(every, settings.refreshMinutes == EVERY[i] ? MF_CHECKED : 0, CMD_EVERY + i,
                    (std::to_wstring((int)EVERY[i]) + L" min").c_str());
    AppendMenuW(menu, 0, CMD_REFRESH, L"Refresh now");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)every, L"Refresh every");
    AppendMenuW(menu, IsWindowVisible(window) ? MF_CHECKED : 0, CMD_SHOW, L"Show widget");
    AppendMenuW(menu, startsWithWindows() ? MF_CHECKED : 0, CMD_STARTUP, L"Start with Windows");
    AppendMenuW(menu, 0, CMD_RESET, L"Reset position and size");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, 0, CMD_EXIT, L"Exit");

    POINT cursor;
    GetCursorPos(&cursor);
    SetForegroundWindow(window);
    menuOpen = true;
    SetTimer(window, TIMER_OUTSIDE, 30, nullptr);
    int choice = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, cursor.x, cursor.y, window, nullptr);
    KillTimer(window, TIMER_OUTSIDE);
    menuOpen = false;
    PostMessageW(window, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (choice) command(choice);
}

// Windows does not always grant focus, and without it the menu never hears
// about clicks elsewhere, so watch the mouse buttons while it is open.
static void closeMenuOnOutsideClick() {
    if (!GetAsyncKeyState(VK_LBUTTON) && !GetAsyncKeyState(VK_RBUTTON) && !GetAsyncKeyState(VK_MBUTTON)) return;
    POINT cursor;
    GetCursorPos(&cursor);
    DWORD owner = 0;
    GetWindowThreadProcessId(WindowFromPoint(cursor), &owner);
    if (owner != GetCurrentProcessId()) EndMenu();
}

static Zone zoneAt(POINT client) {
    if (PtInRect(&buttonZone, client)) return ZONE_BUTTON;
    return PtInRect(&gripZone, client) ? ZONE_GRIP : ZONE_PANEL;
}

static void mouseMoved(POINT client) {
    if (press == PRESS_MOVE || press == PRESS_RESIZE) {
        POINT cursor;
        GetCursorPos(&cursor);
        if (press == PRESS_MOVE) {
            moveTo(pressWindow.left + cursor.x - pressCursor.x, pressWindow.top + cursor.y - pressCursor.y);
        } else {
            // Dragging the edge changes both bars, so each takes half.
            double width = clampWidth(pressWidth + (cursor.x - pressCursor.x) / scaling / 2);
            if (width != settings.barWidth) {
                settings.barWidth = width;
                paint();
            }
        }
        return;
    }
    bool over = zoneAt(client) == ZONE_BUTTON;
    if (over != hover) {
        hover = over;
        paint();
    }
    TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, window, 0};
    TrackMouseEvent(&track);
}

static void mouseReleased(POINT client) {
    Press was = press;
    press = PRESS_NONE;
    ReleaseCapture();
    if (was == PRESS_BUTTON && zoneAt(client) == ZONE_BUTTON) refresh();
    if (was == PRESS_RESIZE) {
        saveSettings(settings);
        placeTooltips();
    }
    if (was == PRESS_MOVE) {
        RECT at;
        GetWindowRect(window, &at);
        if (at.left == pressWindow.left && at.top == pressWindow.top) return;
        settings.placed = true;
        settings.x = at.left;
        settings.y = at.top;
        saveSettings(settings);
    }
}

// Ctrl+scroll. The bottom edge stays put so a taller widget grows upwards.
static void changeHeight(int wheel) {
    // Read from the keyboard itself: the widget usually has no focus.
    if (!(GetAsyncKeyState(VK_CONTROL) & 0x8000)) return;
    double height = clampHeight(settings.barHeight + (wheel > 0 ? 1 : -1));
    if (height == settings.barHeight) return;
    RECT before, after;
    GetWindowRect(window, &before);
    settings.barHeight = height;
    paint();
    GetWindowRect(window, &after);
    int y = before.bottom - (after.bottom - after.top);
    moveTo(before.left, y);
    if (settings.placed) settings.y = y;
    saveSettings(settings);
    placeTooltips();
}

static LRESULT CALLBACK handle(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    if (message == taskbarCreated && taskbarCreated) {
        Shell_NotifyIconW(NIM_ADD, &tray);  // Explorer restarted
        return 0;
    }
    switch (message) {
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONDOWN: {
        Zone zone = zoneAt(point);
        if (message == WM_LBUTTONDBLCLK && zone == ZONE_PANEL) {
            refresh();
            return 0;
        }
        press = zone == ZONE_BUTTON ? PRESS_BUTTON : zone == ZONE_GRIP ? PRESS_RESIZE : PRESS_MOVE;
        GetCursorPos(&pressCursor);
        GetWindowRect(hwnd, &pressWindow);
        pressWidth = settings.barWidth;
        SetCapture(hwnd);
        return 0;
    }
    case WM_MOUSEMOVE: mouseMoved(point); return 0;
    case WM_LBUTTONUP: mouseReleased(point); return 0;
    case WM_CAPTURECHANGED: press = PRESS_NONE; return 0;
    case WM_MOUSELEAVE:
        if (hover) {
            hover = false;
            paint();
        }
        return 0;
    case WM_RBUTTONUP: openMenu(); return 0;
    case WM_MOUSEWHEEL: changeHeight(GET_WHEEL_DELTA_WPARAM(wParam)); return 0;
    case WM_SETCURSOR: {
        POINT cursor;
        GetCursorPos(&cursor);
        ScreenToClient(hwnd, &cursor);
        Zone zone = zoneAt(cursor);
        SetCursor(LoadCursorW(nullptr, zone == ZONE_BUTTON ? IDC_HAND : zone == ZONE_GRIP ? IDC_SIZEWE : IDC_ARROW));
        return TRUE;
    }
    case WM_APP_TRAY:
        if (lParam == WM_LBUTTONUP) toggleShown();
        else if (lParam == WM_RBUTTONUP && !menuOpen) openMenu();
        return 0;
    case WM_APP_RESULT: {
        std::unique_ptr<Provider> next((Provider*)lParam);
        Provider& current = providers[wParam];
        // A failed refresh must not replace newer numbers with an older copy.
        if (!next->problem.empty() && current.checkedAt > next->checkedAt) current.problem = next->problem;
        else current = *next;
        redraw();
        return 0;
    }
    case WM_APP_DONE:
        refreshing = false;
        redraw();
        return 0;
    case WM_TIMER:
        if (wParam == TIMER_TICK) {
            // Also catches a refresh that fell due while the PC slept.
            if (GetTickCount64() - lastRefresh + 5000 >= (ULONGLONG)(settings.refreshMinutes * 60000)) refresh();
            if (IsWindowVisible(hwnd)) paint();
        } else if (wParam == TIMER_TOP) {
            raise();
        } else if (wParam == TIMER_RAISE) {
            KillTimer(hwnd, TIMER_RAISE);
            raise();
        } else if (wParam == TIMER_OUTSIDE) {
            closeMenuOnOutsideClick();
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED: place(); return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &tray);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    CreateMutexW(nullptr, TRUE, L"Local\\UsageWidget");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    Gdiplus::GdiplusStartupInput startup;
    ULONG_PTR gdiplus;
    Gdiplus::GdiplusStartup(&gdiplus, &startup, nullptr);
    INITCOMMONCONTROLSEX controls = {sizeof controls, ICC_WIN95_CLASSES};
    InitCommonControlsEx(&controls);

    settings = loadSettings();
    providers[0].name = L"Claude";
    providers[1].name = L"Antigravity";

    WNDCLASSW type = {};
    type.style = CS_DBLCLKS;
    type.lpfnWndProc = handle;
    type.hInstance = instance;
    type.lpszClassName = L"UsageWidget";
    RegisterClassW(&type);
    window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, type.lpszClassName,
                             L"Usage Widget", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);

    tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                              0, 0, 0, 0, window, nullptr, instance, nullptr);
    static wchar_t resizeTip[] = L"Drag to resize the bars", refreshTip[] = L"Refresh now", emptyTip[] = L"";
    wchar_t* tips[] = {emptyTip, resizeTip, refreshTip};
    for (UINT_PTR id = 1; id <= 3; id++) {
        TOOLINFOW tool = {TTTOOLINFOW_V1_SIZE};
        tool.uFlags = TTF_SUBCLASS;
        tool.hwnd = window;
        tool.uId = id;
        tool.lpszText = tips[id - 1];
        SendMessageW(tooltip, TTM_ADDTOOLW, 0, (LPARAM)&tool);
    }
    SendMessageW(tooltip, TTM_SETMAXTIPWIDTH, 0, 600);
    SendMessageW(tooltip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);

    tray.cbSize = sizeof tray;
    tray.hWnd = window;
    tray.uID = 1;
    tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    tray.uCallbackMessage = WM_APP_TRAY;
    tray.hIcon = trayPicture();
    wcscpy(tray.szTip, L"Usage Widget");
    Shell_NotifyIconW(NIM_ADD, &tray);
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    place();
    ShowWindow(window, SW_SHOWNOACTIVATE);
    // Coalescable timers let Windows batch our wake-ups with others.
    SetCoalescableTimer(window, TIMER_TICK, 30000, nullptr, 2000);
    SetCoalescableTimer(window, TIMER_TOP, 2000, nullptr, 1000);
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, foregroundChanged, 0, 0,
                    WINEVENT_OUTOFCONTEXT);
    refresh();

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    Gdiplus::GdiplusShutdown(gdiplus);
    return 0;
}
