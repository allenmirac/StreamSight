#include "Timestamp.h"

#include <iomanip>
#include <iostream>
#include <sstream>

using namespace streamsight::net;
using namespace std;
using namespace std::chrono;

std::string Timestamp::Localtime() {
  auto now = system_clock::now();
  auto t   = system_clock::to_time_t(now);
  auto ms  = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

  std::tm tm_buf{};
#if defined(_WIN32)
  localtime_s(&tm_buf, &t);
#else
  localtime_r(&t, &tm_buf);
#endif

  std::ostringstream oss;
  oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S")
      << '.' << std::setw(3) << std::setfill('0') << ms.count();
  return oss.str();
}
