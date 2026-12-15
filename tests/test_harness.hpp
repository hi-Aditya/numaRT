// Minimal in-repo test harness (no external dependency, builds offline).
#pragma once

#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace numart_test {

struct Skip { std::string why; };
struct Abort {};

struct Case { const char* name; void (*fn)(); };

inline std::vector<Case>& registry() { static std::vector<Case> r; return r; }
inline int& failures() { static int f = 0; return f; }

struct Registrar {
  Registrar(const char* n, void (*f)()) { registry().push_back({n, f}); }
};

template <class T>
std::string show(const T& v) {
  std::ostringstream o;
  o << std::boolalpha;
  if constexpr (requires { o << v; }) o << v; else o << "<unprintable>";
  return o.str();
}
template <class T>
std::string show(const std::vector<T>& v) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); ++i) { if (i) s += ","; s += show(v[i]); }
  return s + "]";
}

// A lost wakeup or deadlock must FAIL a test, not hang CI forever.
inline void start_watchdog() {
  const char* e = std::getenv("NUMART_TEST_TIMEOUT");
  const long secs = e ? std::atol(e) : 300;
  if (secs <= 0) return;
  std::thread([secs] {
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    std::cerr << "[ TIMEOUT ] test run exceeded " << secs << "s: hang or deadlock?\n";
    std::_Exit(124);
  }).detach();
}

inline int run(int argc, char** argv) {
  start_watchdog();
  const std::string filter = argc > 1 ? argv[1] : "";
  int ran = 0, skipped = 0, failed_tests = 0;
  for (const Case& c : registry()) {
    if (!filter.empty() && std::string(c.name).find(filter) == std::string::npos) continue;
    const int before = failures();
    try {
      c.fn();
    } catch (const Abort&) {
    } catch (const Skip& s) {
      ++skipped;
      std::cerr << "[ SKIPPED ] " << c.name << ": " << s.why << "\n";
      continue;
    } catch (const std::exception& e) {
      ++failures();
      std::cerr << "[ FAIL ] " << c.name << ": unexpected exception: " << e.what() << "\n";
    } catch (...) {
      ++failures();
      std::cerr << "[ FAIL ] " << c.name << ": unexpected non-std exception\n";
    }
    ++ran;
    if (failures() != before) { ++failed_tests; std::cerr << "[ FAIL ] " << c.name << "\n"; }
    else std::cerr << "[  OK  ] " << c.name << "\n";
  }
  std::cerr << ran << " run, " << failed_tests << " failed, " << skipped << " skipped\n";
  return failed_tests == 0 ? 0 : 1;
}

}  // namespace numart_test

#define NUMART_FAIL_(msg)                                                     \
  do {                                                                        \
    std::cerr << __FILE__ << ':' << __LINE__ << ": FAILED: " << msg << "\n";  \
    ++::numart_test::failures();                                              \
  } while (0)

#define TEST(name)                                                            \
  static void name();                                                         \
  static ::numart_test::Registrar registrar_##name(#name, &name);             \
  static void name()

#define CHECK(c) do { if (!(c)) NUMART_FAIL_(#c); } while (0)
#define REQUIRE(c)                                                            \
  do { if (!(c)) { NUMART_FAIL_(#c); throw ::numart_test::Abort{}; } } while (0)
#define CHECK_EQ(a, b)                                                        \
  do {                                                                        \
    auto&& va_ = (a); auto&& vb_ = (b);                                       \
    if (!(va_ == vb_))                                                        \
      NUMART_FAIL_(#a " == " #b " (" << ::numart_test::show(va_) << " vs "    \
                                      << ::numart_test::show(vb_) << ")");    \
  } while (0)
#define CHECK_THROWS(expr, ExType)                                            \
  do {                                                                        \
    bool threw_ = false;                                                      \
    try { (void)(expr); } catch (const ExType&) { threw_ = true; } catch (...) {} \
    if (!threw_) NUMART_FAIL_(#expr " did not throw " #ExType);               \
  } while (0)
#define SKIP(msg) throw ::numart_test::Skip{msg}
