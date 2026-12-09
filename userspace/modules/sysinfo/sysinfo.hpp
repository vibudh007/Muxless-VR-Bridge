// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// GPU and PCIe facts from sysfs. A GPU's own link can be the inside of a
// switch on its board: the usable bandwidth is the slowest hop between it and
// its root port, so every hop on that path is read.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
namespace sysinfo {
struct Link {
    double speed{};    // GT/s; 0 when sysfs does not say.
    unsigned width{};  // Lanes; 0 when sysfs does not say.
};
struct Gpu {
    std::string card, pci, ids, driver, pcieLevel;
    Link link, deviceLink;  // Slowest hop to the root port; the GPU's own hop.
    std::vector<std::string> connected;
};
inline std::string line(const std::filesystem::path&p){std::ifstream f(p);std::string s;std::getline(f,s);return s;}
// DDDD:BB:DD.F
inline bool pciAddress(const std::string&n){
    if(n.size()!=12||n[4]!=':'||n[7]!=':'||n[10]!='.'||n[11]<'0'||n[11]>'7')return false;
    for(int i:{0,1,2,3,5,6,8,9})if(!std::isxdigit(static_cast<unsigned char>(n[i])))return false;
    return true;
}
inline Link link(const std::filesystem::path&device){
    return {std::atof(line(device/"current_link_speed").c_str()),unsigned(std::atoi(line(device/"current_link_width").c_str()))};
}
inline std::vector<Gpu> gpus(){
    namespace fs=std::filesystem;
    std::vector<Gpu> out;std::error_code ec;
    for(const auto&entry:fs::directory_iterator("/sys/class/drm",ec)){
        const auto card=entry.path().filename().string();
        if(card.rfind("card",0)||card.find('-')!=std::string::npos)continue;
        const auto device=fs::canonical(entry.path()/"device",ec);
        if(ec||!pciAddress(device.filename().string())){ec.clear();continue;}
        Gpu gpu{card,device.filename().string()};
        const auto hex=[&](const char*file){auto v=line(device/file);return v.rfind("0x",0)?v:v.substr(2);};
        gpu.ids=hex("vendor")+":"+hex("device");
        gpu.driver=fs::canonical(device/"driver",ec).filename().string();ec.clear();
        gpu.deviceLink=link(device);gpu.link=gpu.deviceLink;
        for(auto hop=device;pciAddress(hop.filename().string());hop=hop.parent_path()){
            const auto l=link(hop);
            if(l.speed&&(!gpu.link.speed||l.speed<gpu.link.speed))gpu.link.speed=l.speed;
            if(l.width&&(!gpu.link.width||l.width<gpu.link.width))gpu.link.width=l.width;
        }
        std::ifstream levels(device/"pp_dpm_pcie");
        for(std::string level;std::getline(levels,level);)if(level.find('*')!=std::string::npos)gpu.pcieLevel=level.substr(0,level.find('*'));
        while(!gpu.pcieLevel.empty()&&gpu.pcieLevel.back()==' ')gpu.pcieLevel.pop_back();
        for(const auto&connector:fs::directory_iterator("/sys/class/drm",ec))
            if(const auto name=connector.path().filename().string();name.rfind(card+"-",0)==0&&line(connector.path()/"status")=="connected")
                gpu.connected.push_back(name.substr(card.size()+1));
        std::sort(gpu.connected.begin(),gpu.connected.end());
        out.push_back(gpu);
    }
    std::sort(out.begin(),out.end(),[](const Gpu&a,const Gpu&b){return a.pci<b.pci;});
    return out;
}
inline std::string describe(const Gpu&g){
    char text[160];
    const auto speed=[](double s){char t[16];std::snprintf(t,sizeof t,"%.1f",s);return std::string(s?t:"?");};
    std::snprintf(text,sizeof text,"%s %s [%s] %s, PCIe %s GT/s x%u",g.card.c_str(),g.pci.c_str(),g.ids.c_str(),
                  g.driver.empty()?"no driver":g.driver.c_str(),speed(g.link.speed).c_str(),g.link.width);
    std::string out=text;
    if(g.link.speed!=g.deviceLink.speed||g.link.width!=g.deviceLink.width)
        out+=" (the GPU's own link reports "+speed(g.deviceLink.speed)+" GT/s x"+std::to_string(g.deviceLink.width)+")";
    if(!g.pcieLevel.empty())out+=", DPM PCIe level "+g.pcieLevel;
    std::string displays;for(const auto&c:g.connected)displays+=(displays.empty()?"":", ")+c;
    return out+", connected: "+(displays.empty()?"none":displays);
}
}
