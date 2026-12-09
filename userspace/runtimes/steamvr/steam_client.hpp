// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Steam client processes and the GPU they were started with. Steam's GPU
// cannot change after startup, so --steam refuses a mismatched running client.
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>
#include "../../modules/gpu/gpu_launch.hpp"
#include "../../modules/process.hpp"
namespace steamvr {
struct SteamProcess {std::string pid;bool dgpu;};
inline std::vector<SteamProcess> steamProcesses(const gpuLaunch::Plan&p,const std::filesystem::path&proc="/proc"){
 std::vector<SteamProcess>result;
 process::each("steam",[&](const std::filesystem::path&dir){
  std::ifstream environment(dir/"environ",std::ios::binary);std::string variable;gpuLaunch::Environment values;
  while(std::getline(environment,variable,'\0')){auto equal=variable.find('=');if(equal!=std::string::npos)values[variable.substr(0,equal)]=variable.substr(equal+1);}
  result.push_back({dir.filename().string(),gpuLaunch::compatible(values,p)});
 },proc);
 return result;
}
inline std::string incompatible(const std::vector<SteamProcess>&processes){
 std::string ids;for(const auto&steam:processes)if(!steam.dgpu){if(!ids.empty())ids+=",";ids+=steam.pid;}return ids;
}
inline void requireDgpuSteam(const gpuLaunch::Plan&p){
 auto ids=incompatible(steamProcesses(p));
 if(!ids.empty())throw std::runtime_error("Steam is already running with a different or unverified GPU selection (PID "+ids+"). Fully exit Steam, then use wmr-gpu-bridge --steam. Its GPU cannot be changed after startup.");
}
}
