// Unbox — download & unpack, minimal WebView UI.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core.hpp"
#include "ui_html.hpp"
#include "webview/webview.h"

#ifdef _WIN32
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#endif

using namespace unbox;

namespace {

webview_t g_w = nullptr;
std::atomic<bool> g_cancel{false};
std::atomic<bool> g_busy{false};
std::thread g_worker;
std::mutex g_mu;
fs::path g_root;

std::ofstream g_up;
fs::path g_up_path;

// ---------- tiny JSON helpers (args arrive as a JSON array of strings/bools) ----
std::string json_str(const std::string& s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
  }
  return o + "\"";
}

void append_utf8(std::string& o, uint32_t cp) {
  if (cp < 0x80) o += (char)cp;
  else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
  else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 0x3F)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
}

std::vector<std::string> json_args(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    char c = s[i];
    if (c == '"') {
      std::string v;
      for (i++; i < s.size() && s[i] != '"'; i++) {
        if (s[i] != '\\') { v += s[i]; continue; }
        char e = s[++i];
        if (e == 'n') v += '\n';
        else if (e == 'r') v += '\r';
        else if (e == 't') v += '\t';
        else if (e == 'u' && i + 4 < s.size()) {
          uint32_t cp = (uint32_t)strtoul(s.substr(i + 1, 4).c_str(), nullptr, 16);
          i += 4;
          if (cp >= 0xD800 && cp < 0xDC00 && s.compare(i + 1, 2, "\\u") == 0) {
            uint32_t lo = (uint32_t)strtoul(s.substr(i + 3, 4).c_str(), nullptr, 16);
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i += 6;
          }
          append_utf8(v, cp);
        } else v += e;
      }
      out.push_back(v);
      i++;
    } else if (isalpha((unsigned char)c)) {
      size_t j = i;
      while (j < s.size() && isalpha((unsigned char)s[j])) j++;
      out.push_back(s.substr(i, j - i));
      i = j;
    } else i++;
  }
  return out;
}

std::string b64_decode(const std::string& in) {
  static int T[256];
  static bool init = false;
  if (!init) {
    for (int i = 0; i < 256; i++) T[i] = -1;
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; i++) T[(unsigned char)a[i]] = i;
    init = true;
  }
  std::string out;
  out.reserve(in.size() * 3 / 4);
  int val = 0, bits = -8;
  for (unsigned char c : in) {
    if (T[c] < 0) continue;
    val = (val << 6) + T[c];
    bits += 6;
    if (bits >= 0) { out += (char)((val >> bits) & 0xFF); bits -= 8; }
  }
  return out;
}

// ---------- native -> JS ---------------------------------------------------------
void on_ui(std::function<void()> fn) {
  auto* f = new std::function<void()>(std::move(fn));
  webview_dispatch(g_w, [](webview_t, void* a) {
    auto* f = static_cast<std::function<void()>*>(a);
    (*f)();
    delete f;
  }, f);
}

void emit(const std::string& json) {
  on_ui([json] { webview_eval(g_w, ("window.__ev&&window.__ev(" + json + ")").c_str()); });
}

ProgressFn make_progress(const char* stage) {
  auto last = std::make_shared<std::chrono::steady_clock::time_point>();
  std::string st = stage;
  return [last, st](uint64_t done, uint64_t total) {
    auto now = std::chrono::steady_clock::now();
    bool final_tick = total && done >= total;
    if (!final_tick && now - *last < std::chrono::milliseconds(60)) return;
    *last = now;
    emit("{\"t\":\"p\",\"stage\":\"" + st + "\",\"done\":" + std::to_string(done) +
         ",\"total\":" + std::to_string(total) + "}");
  };
}

void finish_error(const std::string& msg) { emit("{\"t\":\"err\",\"msg\":" + json_str(msg) + "}"); }

void run_job(std::function<void()> job) {
  if (g_busy.exchange(true)) return;
  if (g_worker.joinable()) g_worker.join();
  g_cancel = false;
  g_worker = std::thread([job] {
    try { job(); }
    catch (const Cancelled&) { emit("{\"t\":\"cancelled\"}"); }
    catch (const Error& e) { finish_error(e.what()); }
    catch (const std::exception& e) { finish_error(std::string("Ошибка: ") + e.what()); }
    g_busy = false;
  });
}

void report_done(const Extracted& r, const fs::path& fallback_dir) {
  emit("{\"t\":\"done\",\"archive\":" + std::string(r.archive ? "true" : "false") +
       ",\"files\":" + std::to_string(r.files) +
       ",\"dir\":" + json_str(to_utf8(r.archive ? r.dir : fallback_dir)) + "}");
}

// ---------- actions ----------------------------------------------------------------
void act_url(const std::string& url, bool delete_archive) {
  run_job([url, delete_archive] {
    auto d = download(url, g_root, make_progress("download"), g_cancel);
    emit("{\"t\":\"name\",\"name\":" + json_str(d.name) + "}");
    auto r = extract(d.path, g_root, make_progress("extract"), g_cancel);
    if (r.archive && delete_archive) { std::error_code ec; fs::remove(d.path, ec); }
    report_done(r, g_root);
  });
}

void act_upload_begin(const std::string& name) {
  std::lock_guard<std::mutex> lk(g_mu);
  fs::path dir = g_root / ".uploads";
  fs::create_directories(dir);
  g_up_path = unique_path(dir / from_utf8(sanitize_name(name)));
  g_up.close();
  g_up.open(g_up_path, std::ios::binary | std::ios::trunc);
}

void act_upload_chunk(const std::string& b64) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_up.is_open()) return;
  std::string raw = b64_decode(b64);
  g_up.write(raw.data(), (std::streamsize)raw.size());
}

void act_upload_end() {
  fs::path p;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_up.close();
    p = g_up_path;
  }
  run_job([p] {
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code ec; fs::remove(p, ec); } } c{p};
    auto r = extract(p, g_root, make_progress("extract"), g_cancel);
    if (!r.archive) throw Error("Это не архив (поддерживаются zip, tar, tar.gz, gz)");
    report_done(r, g_root);
  });
}

void act_open(const std::string& path) {
  fs::path p = from_utf8(path);
  std::error_code ec;
  if (!fs::exists(p, ec)) return;
#ifdef _WIN32
  ShellExecuteW(nullptr, L"open", p.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
  if (fork() == 0) { execlp("open", "open", path.c_str(), (char*)nullptr); _exit(127); }
#else
  if (fork() == 0) { execlp("xdg-open", "xdg-open", path.c_str(), (char*)nullptr); _exit(127); }
#endif
}

fs::path downloads_dir() {
#ifdef _WIN32
  PWSTR w = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &w)) && w) {
    fs::path p(w);
    CoTaskMemFree(w);
    return p;
  }
  const char* h = getenv("USERPROFILE");
#else
  const char* h = getenv("HOME");
#endif
  return fs::path(h ? h : ".") / "Downloads";
}

// ---------- binding glue -----------------------------------------------------------
using Handler = std::function<std::string(const std::vector<std::string>&)>;
std::vector<std::unique_ptr<Handler>> g_handlers;

void bind(const char* name, Handler h) {
  g_handlers.push_back(std::make_unique<Handler>(std::move(h)));
  webview_bind(g_w, name, [](const char* seq, const char* req, void* arg) {
    auto& h = *static_cast<Handler*>(arg);
    std::string res = "null";
    try { res = h(json_args(req)); } catch (...) {}
    webview_return(g_w, seq, 0, res.c_str());
  }, g_handlers.back().get());
}

#ifdef _WIN32
void style_window(void* hwnd_) {
  HWND hwnd = (HWND)hwnd_;
  if (!hwnd) return;
  HICON big = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
  HICON small_ = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
  if (big) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)big);
  if (small_) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)small_);
  DWORD light = 1, sz = sizeof(light);
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
               L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &sz);
  BOOL dark = light == 0;
  DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
}
#endif

int app_main() {
  const char* override_root = getenv("UNBOX_OUT");  // handy for tests
  g_root = override_root ? from_utf8(override_root) : downloads_dir() / "Unbox";
  fs::create_directories(g_root);

  g_w = webview_create(0, nullptr);
  if (!g_w) return 1;
  webview_set_title(g_w, "Unbox");
  webview_set_size(g_w, 460, 560, WEBVIEW_HINT_NONE);
  webview_set_size(g_w, 400, 500, WEBVIEW_HINT_MIN);
#ifdef _WIN32
  style_window(webview_get_window(g_w));
#endif

  bind("ub_ready", [](const auto&) {
    emit("{\"t\":\"dest\",\"dir\":" + json_str(to_utf8(g_root)) + "}");
    return std::string("null");
  });
  bind("ub_url", [](const auto& a) {
    if (a.size() >= 1) act_url(a[0], a.size() < 2 || a[1] != "false");
    return std::string("null");
  });
  bind("ub_upload_begin", [](const auto& a) { act_upload_begin(a.empty() ? "file" : a[0]); return std::string("null"); });
  bind("ub_upload_chunk", [](const auto& a) { if (!a.empty()) act_upload_chunk(a[0]); return std::string("null"); });
  bind("ub_upload_end", [](const auto&) { act_upload_end(); return std::string("null"); });
  bind("ub_cancel", [](const auto&) { g_cancel = true; return std::string("null"); });
  bind("ub_open", [](const auto& a) { if (!a.empty()) act_open(a[0]); return std::string("null"); });

  webview_set_html(g_w, std::string((const char*)UI_HTML, sizeof(UI_HTML)).c_str());
  webview_run(g_w);

  g_cancel = true;
  if (g_worker.joinable()) g_worker.join();
  webview_destroy(g_w);
  std::error_code ec;
  fs::remove_all(g_root / ".uploads", ec);
  return 0;
}

}  // namespace

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  return app_main();
}
#else
int main() { return app_main(); }
#endif
