// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <sstream>
#include <string>
namespace vrProfile {
// Kernels may star several rows (a mask of active workloads). VR counts as
// selected while its row is starred; `current` is the first other starred row,
// the baseline to restore. A negative `current` with VR unstarred means the
// table could not be read or names no active profile.
struct Profiles { int current=-1, vr=-1, custom=-1; bool vrSelected=false; std::string currentName; };
inline Profiles parse(const std::string& text) {
    Profiles result;
    std::istringstream lines(text);std::string line;
    while(std::getline(lines,line)) {
        std::istringstream row(line);unsigned id;std::string name;
        if(!(row>>id>>name)||id>65535)continue;
        const auto mark=name.find_first_of(":*");
        if(mark!=std::string::npos)name.resize(mark);
        if(name.empty())continue;
        const bool starred=line.find('*')!=std::string::npos;
        if(name=="VR"){result.vr=static_cast<int>(id);result.vrSelected|=starred;}
        else if(starred&&result.current<0){result.current=static_cast<int>(id);result.currentName=name;}
        if(name=="CUSTOM")result.custom=static_cast<int>(id);
    }
    return result;
}
}
