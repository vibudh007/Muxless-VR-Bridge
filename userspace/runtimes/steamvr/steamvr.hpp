// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include "../../launch.hpp"
#include "discovery.hpp"
#include "steam_client.hpp"
#include "../../../patches/steamvr/registry.hpp"
namespace steamvr {
inline constexpr const char *appId="250820";
// --steam, or SteamVR's own launch command: Steam passes AppId=250820 and the
// startup script through its launch wrappers, and exports SteamAppId.
inline bool claims(const Launch&l){
    if(l.steam)return true;
    if(const char*id=getenv("SteamAppId");id&&!strcmp(id,appId))return true;
    for(char**arg=l.command.data();*arg;++arg){
        const std::string_view value=*arg,name=value.substr(value.rfind('/')+1);
        if(value=="AppId=250820"||name=="vrstartup.sh"||name=="vrmonitor.sh"||name=="vrmonitor")return true;
    }
    return false;
}
inline pid_t prepare(const Launch&l){
    if(l.steam)requireDgpuSteam(l.gpu);
    unsetenv("DISABLE_MUXLESS_STEAMVR_PATCHES");
    auto config=l.root.parent_path()/"patches";
    setenv("MUXLESS_STEAMVR_PATCH_CONFIG",config.c_str(),1);
    bool enabled=false;
    for(const auto&patch:steamvrPatches::all)if(patch.layer){
        std::ifstream file(config/patch.file);std::string value;
        std::getline(file,value);enabled|=value=="1";
    }
    if(enabled)setenv("MUXLESS_STEAMVR_PATCHES","1",1);
    // Wine-based headset driver hosts otherwise log every stub call at high
    // rates. Proton already defaults games to this; an explicit value is kept.
    if(!l.steam)setenv("WINEDEBUG","-all",0);
    return 0;
}
inline std::string installed(){
    try{auto d=discover();return !d.steamvr.empty()&&std::filesystem::exists(d.steamvr/"bin/linux64/vrcompositor")?d.steamvr.string():std::string();}
    catch(const std::exception&){return {};}
}
inline constexpr Runtime runtime{"steamvr",claims,prepare,installed};
}
