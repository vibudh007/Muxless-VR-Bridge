// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// One directory per run under $XDG_STATE_HOME/wmr-gpu-bridge/runs; the newest
// 3 finished runs are kept, and a run still in use always stays. The launcher's stderr becomes runtime.log, and MUXLESS_LOG_DIR lets the
// core keep a timestamped copy of its lines there.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include "../paths.hpp"
#include "../../version.hpp"
#include "../../third_party/nlohmann/json.hpp"
namespace logging {
// A missing log never stops the launch: it continues on the inherited stderr.
// captureStderr: the launcher's stderr becomes runtime.log. Without it only
// MUXLESS_LOG_DIR is set, for processes started later from this environment.
inline void start(char**command,bool captureStderr=true){
    namespace fs=std::filesystem;
    fs::path runs;
    try{
        runs=paths::state()/"runs";
        auto now=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        auto dir=runs/(std::to_string(now)+"-"+std::to_string(getpid()));fs::create_directories(dir);
        nlohmann::json arguments=nlohmann::json::array();for(char**arg=command;*arg;++arg)arguments.push_back(*arg);
        nlohmann::json info={{"version",MUXLESS_VR_BRIDGE_VERSION},{"pid",getpid()},{"command",command[0]},{"arguments",arguments}};
        {std::ofstream file(dir/"run.json");file<<info.dump(2)<<'\n';if(!file)throw std::runtime_error("Cannot write "+(dir/"run.json").string());}
        if(captureStderr){
            int fd=open((dir/"runtime.log").c_str(),O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
            if(fd<0)throw std::runtime_error("Cannot open session log");
            if(dup2(fd,STDERR_FILENO)<0){close(fd);throw std::runtime_error("Cannot redirect session log");}close(fd);
        }
        setenv("MUXLESS_LOG_DIR",dir.c_str(),1);
    }catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: running without a session log: %s\n",e.what());return;}
    // Keep the newest runs. A run whose launcher process (Steam, with --steam)
    // still lives keeps receiving logs from everything started under it. A
    // failure here only leaves older logs behind.
    std::error_code ec;std::vector<fs::path> old;
    for(fs::directory_iterator it(runs,ec),end;!ec&&it!=end;it.increment(ec))
        if(it->is_directory(ec)&&!it->is_symlink(ec)&&fs::exists(it->path()/"run.json",ec))old.push_back(it->path());
    std::sort(old.begin(),old.end());
    const auto live=[](const fs::path&run){
        const auto name=run.filename().string();const auto dash=name.rfind('-');
        const long pid=dash==std::string::npos?0:std::strtol(name.c_str()+dash+1,nullptr,10);
        return pid>0&&(!kill(pid_t(pid),0)||errno==EPERM);
    };
    old.erase(std::remove_if(old.begin(),old.end(),live),old.end());
    for(size_t i=0;i+3<old.size();i++)fs::remove_all(old[i],ec);
}
}
