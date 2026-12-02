// Headless fake of the webview C API, used ONLY to exercise src/main.cpp without a GUI.
// It replays a script (env UNBOX_SCRIPT) the way the HTML page would call the bound functions
// and prints every JS eval() the app sends back.
#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

typedef void* webview_t;
typedef enum { WEBVIEW_HINT_NONE, WEBVIEW_HINT_MIN, WEBVIEW_HINT_MAX, WEBVIEW_HINT_FIXED } webview_hint_t;

namespace stubwv {
struct State {
  std::map<std::string, std::pair<void (*)(const char*, const char*, void*), void*>> binds;
  std::deque<std::pair<void (*)(webview_t, void*), void*>> q;
  std::mutex mu;
  bool terminal = false;
  int seq = 0;
};
inline State& S() { static State s; return s; }
inline void drain(webview_t w) {
  for (;;) {
    std::pair<void (*)(webview_t, void*), void*> it;
    { std::lock_guard<std::mutex> l(S().mu); if (S().q.empty()) return; it = S().q.front(); S().q.pop_front(); }
    it.first(w, it.second);
  }
}
}  // namespace stubwv

inline webview_t webview_create(int, void*) { return (webview_t)1; }
inline void webview_destroy(webview_t) {}
inline void webview_set_title(webview_t, const char*) {}
inline void webview_set_size(webview_t, int, int, webview_hint_t) {}
inline void webview_set_html(webview_t, const char*) {}
inline void* webview_get_window(webview_t) { return nullptr; }
inline void webview_bind(webview_t, const char* n, void (*fn)(const char*, const char*, void*), void* a) {
  stubwv::S().binds[n] = {fn, a};
}
inline void webview_return(webview_t, const char*, int, const char*) {}
inline void webview_dispatch(webview_t, void (*fn)(webview_t, void*), void* a) {
  std::lock_guard<std::mutex> l(stubwv::S().mu);
  stubwv::S().q.push_back({fn, a});
}
inline void webview_eval(webview_t, const char* js) {
  std::string s = js;
  printf("EVAL %s\n", s.c_str());
  fflush(stdout);
  if (s.find("\"t\":\"done\"") != std::string::npos || s.find("\"t\":\"err\"") != std::string::npos ||
      s.find("\"t\":\"cancelled\"") != std::string::npos)
    stubwv::S().terminal = true;
}
inline void webview_run(webview_t w) {
  const char* path = getenv("UNBOX_SCRIPT");
  std::ifstream f(path ? path : "/dev/null");
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream is(line);
    std::string cmd;
    is >> cmd;
    if (cmd == "call") {
      std::string name;
      is >> name;
      std::string args;
      std::getline(is, args);
      auto b = stubwv::S().binds.at(name);
      stubwv::S().terminal = false;
      b.first("1", args.c_str(), b.second);
    } else if (cmd == "wait_terminal") {
      for (int i = 0; i < 3000 && !stubwv::S().terminal; i++) {
        stubwv::drain(w);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      stubwv::drain(w);
      if (!stubwv::S().terminal) printf("TIMEOUT\n");
    } else if (cmd == "sleep") {
      int ms; is >> ms;
      auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
      while (std::chrono::steady_clock::now() < end) { stubwv::drain(w); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
  }
  stubwv::drain(w);
}
