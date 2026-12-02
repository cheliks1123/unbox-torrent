// Unbox core: download + unpack (zip, zip64, tar, tar.gz, gz). No UI code here.
#pragma once
#include <zlib.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace unbox {
namespace fs = std::filesystem;

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Cancelled {};

using ProgressFn = std::function<void(uint64_t done, uint64_t total)>;

// ---------- paths / names ----------------------------------------------------
inline fs::path from_utf8(const std::string& s) {
#if defined(_WIN32)
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
  return fs::path(w);
#else
  return fs::path(s);
#endif
}
inline std::string to_utf8(const fs::path& p) {
#if defined(_WIN32)
  std::wstring w = p.wstring();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
#else
  return p.string();
#endif
}

inline std::string sanitize_name(std::string s) {
  for (auto& c : s)
    if ((unsigned char)c < 32 || strchr("<>:\"/\\|?*", c)) c = '_';
  while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
  while (!s.empty() && s.front() == ' ') s.erase(s.begin());
  if (s.empty() || s == "." || s == "..") s = "download";
  if (s.size() > 150) s.resize(150);
  return s;
}

inline std::string percent_decode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() + 0 && isxdigit((unsigned char)s[i + 1]) &&
        isxdigit((unsigned char)s[i + 2])) {
      o += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16);
      i += 2;
    } else {
      o += s[i];
    }
  }
  return o;
}

inline std::string name_from_url(const std::string& url) {
  std::string u = url;
  auto cut = u.find_first_of("?#");
  if (cut != std::string::npos) u.resize(cut);
  auto scheme = u.find("://");
  if (scheme != std::string::npos) u = u.substr(scheme + 3);
  auto slash = u.find('/');
  u = (slash == std::string::npos) ? "" : u.substr(slash);
  while (!u.empty() && u.back() == '/') u.pop_back();
  auto last = u.find_last_of('/');
  if (last != std::string::npos) u = u.substr(last + 1);
  return sanitize_name(percent_decode(u));
}

// Content-Disposition: attachment; filename="a.zip"; filename*=UTF-8''a%20b.zip
inline std::string name_from_disposition(const std::string& h) {
  auto lower = h;
  for (auto& c : lower) c = (char)tolower((unsigned char)c);
  auto p = lower.find("filename*=");
  if (p != std::string::npos) {
    auto q = h.find("''", p);
    if (q != std::string::npos) {
      auto e = h.find_first_of(";\r\n", q);
      return sanitize_name(percent_decode(h.substr(q + 2, e == std::string::npos ? e : e - q - 2)));
    }
  }
  p = lower.find("filename=");
  if (p == std::string::npos) return "";
  p += 9;
  std::string v;
  if (p < h.size() && h[p] == '"') {
    auto e = h.find('"', p + 1);
    v = h.substr(p + 1, e == std::string::npos ? e : e - p - 1);
  } else {
    auto e = h.find_first_of(";\r\n", p);
    v = h.substr(p, e == std::string::npos ? e : e - p);
  }
  return sanitize_name(v);
}

inline fs::path unique_path(const fs::path& p) {
  std::error_code ec;
  if (!fs::exists(p, ec)) return p;
  for (int i = 2; i < 10000; i++) {
    fs::path q = p;
    q.replace_filename(p.stem().string() + " (" + std::to_string(i) + ")" + p.extension().string());
    if (!fs::exists(q, ec)) return q;
  }
  return p;
}

// Name of the folder an archive is unpacked into: "foo.tar.gz" -> "foo"
inline std::string archive_base(const std::string& name) {
  std::string n = name, l = name;
  for (auto& c : l) c = (char)tolower((unsigned char)c);
  for (const char* ext : {".tar.gz", ".tgz", ".zip", ".tar", ".gz"}) {
    size_t e = strlen(ext);
    if (l.size() > e && l.compare(l.size() - e, e, ext) == 0) {
      n.resize(n.size() - e);
      break;
    }
  }
  return sanitize_name(n);
}

// Joins an archive entry name to root; throws on path traversal ("zip slip").
inline fs::path safe_join(const fs::path& root, std::string name) {
  for (auto& c : name)
    if (c == '\\') c = '/';
  if (!name.empty() && name[0] == '/') throw Error("Небезопасный архив: абсолютный путь");
  if (name.size() > 1 && name[1] == ':') throw Error("Небезопасный архив: путь с диском");
  fs::path out = root;
  size_t i = 0;
  while (i <= name.size()) {
    size_t j = name.find('/', i);
    if (j == std::string::npos) j = name.size();
    std::string seg = name.substr(i, j - i);
    if (seg == "..") throw Error("Небезопасный архив: выход за пределы папки");
    if (!seg.empty() && seg != ".") out /= from_utf8(seg);
    i = j + 1;
  }
  return out;
}

// ---------- download ---------------------------------------------------------
struct Downloaded {
  fs::path path;
  std::string name;
};

inline Downloaded download(const std::string& url, const fs::path& dir, const ProgressFn& progress,
                           const std::atomic<bool>& cancel) {
  fs::create_directories(dir);
  if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)
    throw Error("Нужна ссылка, начинающаяся с http:// или https://");
  fs::path part = dir / ".unbox-download.part";
  std::string name;
  std::string url_name = name_from_url(url);

#ifdef _WIN32
  auto widen = [](const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
  };
  struct H {
    HINTERNET h = nullptr;
    ~H() { if (h) WinHttpCloseHandle(h); }
  } ses, con, req;
  std::wstring wurl = widen(url);
  URL_COMPONENTSW uc{};
  uc.dwStructSize = sizeof(uc);
  uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) throw Error("Некорректная ссылка");
  std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength + uc.dwExtraInfoLength);
  ses.h = WinHttpOpen(L"Unbox/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
  if (!ses.h) throw Error("Не удалось открыть сетевую сессию");
  con.h = WinHttpConnect(ses.h, host.c_str(), uc.nPort, 0);
  if (!con.h) throw Error("Не удалось подключиться к серверу");
  req.h = WinHttpOpenRequest(con.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
  if (!req.h) throw Error("Не удалось создать запрос");
  if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
      !WinHttpReceiveResponse(req.h, nullptr))
    throw Error("Нет соединения с сервером");
  DWORD status = 0, sz = sizeof(status);
  WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
  if (status >= 400) throw Error("Сервер ответил ошибкой " + std::to_string(status));
  uint64_t total = 0;
  {
    wchar_t fu[2048]{};
    DWORD fl = sizeof(fu);
    if (WinHttpQueryOption(req.h, WINHTTP_OPTION_URL, fu, &fl)) {
      int n = WideCharToMultiByte(CP_UTF8, 0, fu, -1, nullptr, 0, nullptr, nullptr);
      std::string u8(n > 0 ? n - 1 : 0, '\0');
      WideCharToMultiByte(CP_UTF8, 0, fu, -1, u8.data(), n, nullptr, nullptr);
      url_name = name_from_url(u8);
    }
    wchar_t buf[64]{};
    DWORD bl = sizeof(buf);
    if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, buf,
                            &bl, WINHTTP_NO_HEADER_INDEX))
      total = _wtoi64(buf);
    wchar_t cd[1024]{};
    DWORD cl = sizeof(cd);
    if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_DISPOSITION, WINHTTP_HEADER_NAME_BY_INDEX,
                            cd, &cl, WINHTTP_NO_HEADER_INDEX)) {
      int n = WideCharToMultiByte(CP_UTF8, 0, cd, -1, nullptr, 0, nullptr, nullptr);
      std::string s(n, '\0');
      WideCharToMultiByte(CP_UTF8, 0, cd, -1, s.data(), n, nullptr, nullptr);
      name = name_from_disposition(s);
    }
  }
  {
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    if (!out) throw Error("Не удалось записать файл");
    std::vector<char> buf(64 * 1024);
    uint64_t done = 0;
    for (;;) {
      if (cancel) { out.close(); fs::remove(part); throw Cancelled(); }
      DWORD avail = 0, got = 0;
      if (!WinHttpQueryDataAvailable(req.h, &avail)) throw Error("Обрыв соединения");
      if (avail == 0) break;
      if (avail > buf.size()) avail = (DWORD)buf.size();
      if (!WinHttpReadData(req.h, buf.data(), avail, &got)) throw Error("Обрыв соединения");
      if (got == 0) break;
      out.write(buf.data(), got);
      done += got;
      progress(done, total);
    }
    progress(done, total ? total : done);
  }
#else
  fs::path hdr = dir / ".unbox-headers.txt";
  std::error_code ec;
  fs::remove(part, ec);
  fs::remove(hdr, ec);
  pid_t pid = fork();
  if (pid < 0) throw Error("Не удалось запустить загрузку");
  if (pid == 0) {
    std::string p = part.string(), h = hdr.string();
    execlp("curl", "curl", "-L", "-f", "-sS", "--max-redirs", "10", "-A", "Unbox/1.0", "-D",
           h.c_str(), "-o", p.c_str(), url.c_str(), (char*)nullptr);
    _exit(127);
  }
  std::string last_location;
  auto parse_headers = [&](uint64_t& total_out, std::string& disp_out) {
    std::ifstream f(hdr);
    std::string line, block_len, block_disp;
    total_out = 0;
    disp_out.clear();
    last_location.clear();
    while (std::getline(f, line)) {
      if (line.compare(0, 5, "HTTP/") == 0) { total_out = 0; disp_out.clear(); }
      std::string l = line;
      for (auto& c : l) c = (char)tolower((unsigned char)c);
      if (l.compare(0, 15, "content-length:") == 0) total_out = strtoull(line.c_str() + 15, nullptr, 10);
      if (l.compare(0, 20, "content-disposition:") == 0) disp_out = line.substr(20);
      if (l.compare(0, 9, "location:") == 0) {
        last_location = line.substr(9);
        while (!last_location.empty() && isspace((unsigned char)last_location.back())) last_location.pop_back();
        while (!last_location.empty() && isspace((unsigned char)last_location.front())) last_location.erase(last_location.begin());
      }
    }
  };
  uint64_t total = 0;
  std::string disp;
  int st = 0;
  for (;;) {
    if (cancel) {
      kill(pid, SIGTERM);
      waitpid(pid, &st, 0);
      fs::remove(part, ec);
      fs::remove(hdr, ec);
      throw Cancelled();
    }
    pid_t r = waitpid(pid, &st, WNOHANG);
    parse_headers(total, disp);
    uint64_t done = fs::exists(part, ec) ? (uint64_t)fs::file_size(part, ec) : 0;
    progress(done, total);
    if (r == pid) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
  }
  parse_headers(total, disp);
  fs::remove(hdr, ec);
  int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  if (code != 0) {
    fs::remove(part, ec);
    switch (code) {
      case 127: throw Error("Не найден curl — установите его для загрузки");
      case 6: throw Error("Не удалось найти сервер");
      case 7: throw Error("Нет соединения с сервером");
      case 22: throw Error("Сервер ответил ошибкой (файл недоступен)");
      case 35: case 60: throw Error("Ошибка защищённого соединения");
      default: throw Error("Ошибка загрузки (код " + std::to_string(code) + ")");
    }
  }
  if (!disp.empty()) name = name_from_disposition(disp);
  if (name.empty() && !last_location.empty()) url_name = name_from_url(last_location);  // after redirects
  { uint64_t d = (uint64_t)fs::file_size(part, ec); progress(d, d); }
#endif

  if (name.empty()) name = url_name;
  fs::path final_path = unique_path(dir / from_utf8(name));
  fs::rename(part, final_path);
  return {final_path, to_utf8(final_path.filename())};
}

// ---------- extraction -------------------------------------------------------
struct Extracted {
  bool archive = false;
  fs::path dir;
  uint64_t files = 0;
};

namespace detail {
inline uint16_t rd16(const unsigned char* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const unsigned char* p) { return rd16(p) | ((uint32_t)rd16(p + 2) << 16); }
inline uint64_t rd64(const unsigned char* p) { return rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

struct ZipEntry {
  std::string name;
  uint16_t flags, method;
  uint32_t crc;
  uint64_t csize, usize, offset;
};

inline std::vector<ZipEntry> zip_list(std::ifstream& f, uint64_t fsize) {
  uint64_t tail = std::min<uint64_t>(fsize, 65557 + 22);
  std::vector<unsigned char> b(tail);
  f.seekg((std::streamoff)(fsize - tail));
  f.read((char*)b.data(), (std::streamsize)tail);
  int64_t e = -1;
  for (int64_t i = (int64_t)tail - 22; i >= 0; i--)
    if (rd32(&b[i]) == 0x06054b50) { e = i; break; }
  if (e < 0) throw Error("Повреждённый zip: не найден каталог");
  uint64_t count = rd16(&b[e + 10]), cdsize = rd32(&b[e + 12]), cdoff = rd32(&b[e + 16]);
  if (count == 0xFFFF || cdsize == 0xFFFFFFFFu || cdoff == 0xFFFFFFFFu) {
    if (e >= 20 && rd32(&b[e - 20]) == 0x07064b50) {
      uint64_t o = rd64(&b[e - 20 + 8]);
      unsigned char z[56];
      f.seekg((std::streamoff)o);
      f.read((char*)z, 56);
      if (rd32(z) != 0x06064b50) throw Error("Повреждённый zip64");
      count = rd64(z + 32);
      cdsize = rd64(z + 40);
      cdoff = rd64(z + 48);
    }
  }
  if (cdoff + cdsize > fsize) throw Error("Повреждённый zip: неверный каталог");
  std::vector<unsigned char> cd(cdsize);
  f.seekg((std::streamoff)cdoff);
  f.read((char*)cd.data(), (std::streamsize)cdsize);
  std::vector<ZipEntry> out;
  size_t p = 0;
  for (uint64_t i = 0; i < count; i++) {
    if (p + 46 > cd.size() || rd32(&cd[p]) != 0x02014b50) throw Error("Повреждённый zip: запись каталога");
    ZipEntry z;
    z.flags = rd16(&cd[p + 8]);
    z.method = rd16(&cd[p + 10]);
    z.crc = rd32(&cd[p + 16]);
    z.csize = rd32(&cd[p + 20]);
    z.usize = rd32(&cd[p + 24]);
    uint16_t nl = rd16(&cd[p + 28]), el = rd16(&cd[p + 30]), cl = rd16(&cd[p + 32]);
    z.offset = rd32(&cd[p + 42]);
    if (p + 46 + nl + el + cl > cd.size()) throw Error("Повреждённый zip: запись каталога");
    z.name.assign((const char*)&cd[p + 46], nl);
    size_t x = p + 46 + nl, xe = x + el;
    while (x + 4 <= xe) {
      uint16_t id = rd16(&cd[x]), sz = rd16(&cd[x + 2]);
      if (id == 1) {  // zip64 extended info
        size_t q = x + 4;
        if (z.usize == 0xFFFFFFFFu && q + 8 <= x + 4 + sz) { z.usize = rd64(&cd[q]); q += 8; }
        if (z.csize == 0xFFFFFFFFu && q + 8 <= x + 4 + sz) { z.csize = rd64(&cd[q]); q += 8; }
        if (z.offset == 0xFFFFFFFFu && q + 8 <= x + 4 + sz) { z.offset = rd64(&cd[q]); q += 8; }
      }
      x += 4 + sz;
    }
    out.push_back(std::move(z));
    p += 46 + nl + el + cl;
  }
  return out;
}

inline void check_cancel(const std::atomic<bool>& c) {
  if (c) throw Cancelled();
}

inline Extracted extract_zip(const fs::path& file, const fs::path& dest, const ProgressFn& progress,
                             const std::atomic<bool>& cancel) {
  std::ifstream f(file, std::ios::binary);
  if (!f) throw Error("Не удалось открыть архив");
  uint64_t fsize = fs::file_size(file);
  auto entries = zip_list(f, fsize);
  uint64_t total = 0, done = 0, files = 0;
  for (auto& e : entries) total += e.usize;
  // validate every path before writing anything
  for (auto& e : entries) safe_join(dest, e.name);
  fs::create_directories(dest);
  std::vector<unsigned char> in(64 * 1024), out(256 * 1024);
  for (auto& e : entries) {
    check_cancel(cancel);
    fs::path target = safe_join(dest, e.name);
    if (!e.name.empty() && (e.name.back() == '/' || e.name.back() == '\\')) {
      fs::create_directories(target);
      continue;
    }
    if (e.flags & 1) throw Error("Архив защищён паролем — такие пока не поддерживаются");
    if (e.method != 0 && e.method != 8)
      throw Error("Неподдерживаемый метод сжатия в zip (" + std::to_string(e.method) + ")");
    unsigned char lh[30];
    f.seekg((std::streamoff)e.offset);
    f.read((char*)lh, 30);
    if (!f || rd32(lh) != 0x04034b50) throw Error("Повреждённый zip: локальный заголовок");
    f.seekg((std::streamoff)(e.offset + 30 + rd16(lh + 26) + rd16(lh + 28)));
    fs::create_directories(target.parent_path());
    std::ofstream o(target, std::ios::binary | std::ios::trunc);
    if (!o) throw Error("Не удалось создать файл: " + e.name);
    uint32_t crc = crc32(0L, Z_NULL, 0);
    uint64_t left = e.csize, written = 0;
    z_stream zs{};
    bool inflating = e.method == 8;
    if (inflating && inflateInit2(&zs, -15) != Z_OK) throw Error("Ошибка zlib");
    bool end = false;
    while (left > 0 || (inflating && !end)) {
      check_cancel(cancel);
      size_t n = (size_t)std::min<uint64_t>(left, in.size());
      if (n) {
        f.read((char*)in.data(), (std::streamsize)n);
        if ((size_t)f.gcount() != n) { if (inflating) inflateEnd(&zs); throw Error("Архив обрезан"); }
        left -= n;
      }
      if (!inflating) {
        crc = crc32(crc, in.data(), (uInt)n);
        o.write((const char*)in.data(), (std::streamsize)n);
        written += n;
        done += n;
        progress(done, total);
        continue;
      }
      zs.next_in = in.data();
      zs.avail_in = (uInt)n;
      do {
        zs.next_out = out.data();
        zs.avail_out = (uInt)out.size();
        int r = inflate(&zs, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) {
          inflateEnd(&zs);
          throw Error("Повреждённые данные в файле: " + e.name);
        }
        size_t got = out.size() - zs.avail_out;
        if (got) {
          crc = crc32(crc, out.data(), (uInt)got);
          o.write((const char*)out.data(), (std::streamsize)got);
          written += got;
          done += got;
          progress(done, total);
        }
        if (r == Z_STREAM_END) { end = true; break; }
        if (r == Z_BUF_ERROR && zs.avail_in == 0) break;
      } while (zs.avail_out == 0 || zs.avail_in > 0);
      if (n == 0 && !end) { inflateEnd(&zs); throw Error("Архив обрезан"); }
    }
    if (inflating) inflateEnd(&zs);
    o.close();
    if (crc != e.crc || written != e.usize) throw Error("Контрольная сумма не совпала: " + e.name);
    files++;
  }
  progress(total, total);
  return {true, dest, files};
}

inline uint64_t tar_num(const unsigned char* p, size_t n) {
  if (p[0] & 0x80) {  // base-256
    uint64_t v = p[0] & 0x7F;
    for (size_t i = 1; i < n; i++) v = (v << 8) | p[i];
    return v;
  }
  uint64_t v = 0;
  for (size_t i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (p[i] - '0');
  return v;
}

inline Extracted extract_tar(const fs::path& file, const fs::path& dest, const ProgressFn& progress,
                             const std::atomic<bool>& cancel) {
  std::ifstream f(file, std::ios::binary);
  if (!f) throw Error("Не удалось открыть архив");
  uint64_t total = fs::file_size(file), pos = 0, files = 0;
  fs::create_directories(dest);
  std::string longname, paxpath;
  std::vector<char> buf(256 * 1024);
  unsigned char h[512];
  while (f.read((char*)h, 512)) {
    check_cancel(cancel);
    pos += 512;
    bool zero = true;
    for (int i = 0; i < 512 && zero; i++) zero = h[i] == 0;
    if (zero) break;
    std::string name((const char*)h, strnlen((const char*)h, 100));
    if (memcmp(h + 257, "ustar", 5) == 0 && h[345]) {
      std::string pre((const char*)h + 345, strnlen((const char*)h + 345, 155));
      name = pre + "/" + name;
    }
    uint64_t size = tar_num(h + 124, 12);
    char type = (char)h[156];
    uint64_t padded = (size + 511) / 512 * 512;
    if (type == 'L' || type == 'x') {
      std::string data(size, '\0');
      f.read(data.data(), (std::streamsize)size);
      f.seekg((std::streamoff)(padded - size), std::ios::cur);
      pos += padded;
      if (type == 'L') {
        longname = data.substr(0, strnlen(data.c_str(), data.size()));
      } else {  // pax: "len key=value\n"
        size_t i = 0;
        while (i < data.size()) {
          size_t sp = data.find(' ', i);
          if (sp == std::string::npos) break;
          size_t len = strtoull(data.c_str() + i, nullptr, 10);
          if (len == 0 || i + len > data.size()) break;
          std::string rec = data.substr(sp + 1, i + len - sp - 2);
          if (rec.compare(0, 5, "path=") == 0) paxpath = rec.substr(5);
          i += len;
        }
      }
      continue;
    }
    if (!longname.empty()) { name = longname; longname.clear(); }
    if (!paxpath.empty()) { name = paxpath; paxpath.clear(); }
    if (type == 'g') {
      f.seekg((std::streamoff)padded, std::ios::cur);
      pos += padded;
      continue;
    }
    if (type == '5' || (type != '1' && type != '2' && !name.empty() && name.back() == '/')) {
      fs::create_directories(safe_join(dest, name));
    } else if (type == '0' || type == '\0' || type == '7') {
      fs::path target = safe_join(dest, name);
      fs::create_directories(target.parent_path());
      std::ofstream o(target, std::ios::binary | std::ios::trunc);
      if (!o) throw Error("Не удалось создать файл: " + name);
      uint64_t left = size;
      while (left) {
        check_cancel(cancel);
        size_t n = (size_t)std::min<uint64_t>(left, buf.size());
        f.read(buf.data(), (std::streamsize)n);
        if ((size_t)f.gcount() != n) throw Error("Архив обрезан");
        o.write(buf.data(), (std::streamsize)n);
        left -= n;
        progress(pos + (size - left), total);
      }
      f.seekg((std::streamoff)(padded - size), std::ios::cur);
      files++;
    } else {  // links, devices: skipped on purpose
      f.seekg((std::streamoff)padded, std::ios::cur);
    }
    pos += padded;
    progress(std::min(pos, total), total);
  }
  progress(total, total);
  return {true, dest, files};
}

// gunzip into a temp file; returns false if not a gzip stream
inline void gunzip(const fs::path& in, const fs::path& out, const ProgressFn& progress,
                   const std::atomic<bool>& cancel) {
  std::ifstream f(in, std::ios::binary);
  std::ofstream o(out, std::ios::binary | std::ios::trunc);
  if (!f || !o) throw Error("Не удалось распаковать gzip");
  uint64_t total = fs::file_size(in), read = 0;
  std::vector<unsigned char> ib(64 * 1024), ob(256 * 1024);
  z_stream zs{};
  if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) throw Error("Ошибка zlib");
  int r = Z_OK;
  while (r != Z_STREAM_END) {
    check_cancel(cancel);
    f.read((char*)ib.data(), (std::streamsize)ib.size());
    size_t n = (size_t)f.gcount();
    if (n == 0) { inflateEnd(&zs); throw Error("Архив обрезан"); }
    read += n;
    zs.next_in = ib.data();
    zs.avail_in = (uInt)n;
    do {
      zs.next_out = ob.data();
      zs.avail_out = (uInt)ob.size();
      r = inflate(&zs, Z_NO_FLUSH);
      if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) { inflateEnd(&zs); throw Error("Повреждённый gzip"); }
      o.write((const char*)ob.data(), (std::streamsize)(ob.size() - zs.avail_out));
      if (r == Z_STREAM_END) break;
    } while (zs.avail_out == 0);
    progress(read, total);
  }
  inflateEnd(&zs);
}
}  // namespace detail

// Unpacks `file` into a new folder under `out_root`. If the file is not an archive,
// returns archive=false and does nothing.
inline Extracted extract(const fs::path& file, const fs::path& out_root, const ProgressFn& progress,
                         const std::atomic<bool>& cancel) {
  unsigned char m[512] = {0};
  {
    std::ifstream f(file, std::ios::binary);
    if (!f) throw Error("Не удалось открыть файл");
    f.read((char*)m, 512);
  }
  std::string fname = to_utf8(file.filename());
  fs::path dest = unique_path(out_root / from_utf8(archive_base(fname)));
  bool is_zip = m[0] == 'P' && m[1] == 'K' && (m[2] == 3 || m[2] == 5);
  bool is_gz = m[0] == 0x1f && m[1] == 0x8b;
  bool is_tar = memcmp(m + 257, "ustar", 5) == 0;
  try {
    if (is_zip) return detail::extract_zip(file, dest, progress, cancel);
    if (is_tar) return detail::extract_tar(file, dest, progress, cancel);
    if (is_gz) {
      fs::path tmp = out_root / ".unbox-gunzip.tmp";
      detail::gunzip(file, tmp, progress, cancel);
      unsigned char t[512] = {0};
      { std::ifstream tf(tmp, std::ios::binary); tf.read((char*)t, 512); }
      if (memcmp(t + 257, "ustar", 5) == 0) {
        auto r = detail::extract_tar(tmp, dest, [](uint64_t, uint64_t) {}, cancel);
        std::error_code ec;
        fs::remove(tmp, ec);
        return r;
      }
      fs::create_directories(dest);
      std::string inner = archive_base(fname);
      if (inner == fname) inner += ".out";
      fs::rename(tmp, dest / from_utf8(inner));
      return {true, dest, 1};
    }
  } catch (...) {
    std::error_code ec;
    fs::remove_all(dest, ec);  // never leave a half-unpacked folder behind
    fs::remove(out_root / ".unbox-gunzip.tmp", ec);
    throw;
  }
  return {};
}

}  // namespace unbox
