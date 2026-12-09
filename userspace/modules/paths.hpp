// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
namespace paths {
inline std::filesystem::path home(){const char*h=getenv("HOME");if(!h)throw std::runtime_error("HOME unset");return h;}
inline std::filesystem::path xdg(const char*key,const std::filesystem::path&fallback){const char*v=getenv(key);return v&&*v?std::filesystem::path(v):fallback;}
inline std::filesystem::path state(){return xdg("XDG_STATE_HOME",home()/".local/state")/"wmr-gpu-bridge";}
inline std::string read(const std::filesystem::path&p){std::ifstream f(p,std::ios::binary);return std::string(std::istreambuf_iterator<char>(f),{});}
}
