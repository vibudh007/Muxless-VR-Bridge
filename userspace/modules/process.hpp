// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// This user's live processes, by executable name, and listening sockets.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
namespace process {
// SteamVR changes its main-thread comm. argv[0] still identifies the executable.
inline bool named(const std::filesystem::path& dir,const std::string& wanted){
 std::ifstream nameFile(dir/"comm");std::string name;std::getline(nameFile,name);
 if(name==wanted)return true;
 std::ifstream command(dir/"cmdline",std::ios::binary);std::string executable;std::getline(command,executable,'\0');
 return !executable.empty()&&std::filesystem::path(executable).filename()==wanted;
}
inline bool zombie(const std::filesystem::path& dir){
 std::ifstream statFile(dir/"stat");std::string status;std::getline(statFile,status);auto close=status.rfind(')');
 return close!=std::string::npos&&status.size()>close+2&&status[close+2]=='Z';
}
// Calls visit(dir) for each live process of this user named `name`.
template<class Visit> void each(const std::string&name,Visit visit,const std::filesystem::path&proc="/proc"){
 std::error_code ec;
 for(const auto&e:std::filesystem::directory_iterator(proc,ec)){
  auto id=e.path().filename().string();if(id.empty()||id.find_first_not_of("0123456789")!=std::string::npos)continue;
  struct stat st{};if(stat(e.path().c_str(),&st)||st.st_uid!=getuid())continue;
  if(named(e.path(),name)&&!zombie(e.path()))visit(e.path());
 }
}
inline std::vector<int> ids(const std::string&name,const std::filesystem::path&proc="/proc"){
 std::vector<int>out;each(name,[&](const std::filesystem::path&p){out.push_back(std::stoi(p.filename().string()));},proc);return out;
}
// Whether a unix socket listens at `address`: a path, or "@name" for an
// abstract one. Read from /proc/net/unix, because connecting to test it would
// engage whatever serves it (a service, or systemd's socket activation).
// Paths compare normalised: "/run/user/1000//x" is the same file as "/run/user/1000/x".
inline bool listening(const std::string& address){
 const auto wanted=address[0]=='@'?address:std::filesystem::path(address).lexically_normal().string();
 std::ifstream sockets("/proc/net/unix");std::string line;std::getline(sockets,line);
 for(unsigned long flags;std::getline(sockets,line);){
  int path=0;
  if(std::sscanf(line.c_str(),"%*s %*s %*s %lx %*s %*s %*s %n",&flags,&path)<1||!path||!(flags&0x10000))continue; // __SO_ACCEPTCON
  const std::string name=line.substr(path);
  if((name[0]=='@'?name:std::filesystem::path(name).lexically_normal().string())==wanted)return true;
 }
 return false;
}
}
