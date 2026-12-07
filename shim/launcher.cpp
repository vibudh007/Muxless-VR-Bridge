// SPDX-License-Identifier: GPL-3.0-or-later
#include <unistd.h>
#include <fcntl.h>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <algorithm>
#include "version.hpp"
#include "gpu_launch.hpp"
#include "third_party/nlohmann/json.hpp"
namespace fs = std::filesystem;
static fs::path installation() {
    char path[4096];auto n=readlink("/proc/self/exe",path,sizeof(path)-1);
    if(n<0||n>=ssize_t(sizeof(path)-1))throw std::runtime_error("Cannot locate launcher");
    path[n]=0;
    return fs::path(path).parent_path().parent_path()/"lib/wmr-gpu-bridge"/MUXLESS_VR_BRIDGE_VERSION;
}
static void activate(const fs::path& root,const gpuLaunch::Plan&gpu) {
    gpuLaunch::apply(gpu);
    unsetenv("MUXLESS_MINIMAL");
    if(setenv("V3_ENABLE_LAYER","1",1)||setenv("V3_OUTPUT","headset",0)||setenv("V3_TRANSPORT","auto",0))
        throw std::runtime_error("Cannot configure the Vulkan bridge");
    // Only the package's bridge and configured repairs may handle SteamVR.
    setenv("DISABLE_MUXLESS_MINIMAL","1",1);
    unsetenv("DISABLE_MUXLESS_VR_BRIDGE");
    setenv("DISABLE_WMR_GPU_BRIDGE","1",1);
    setenv("DISABLE_STEAMVR_RUNTIME_PATCHES","1",1);
    setenv("DISABLE_MUXLESS_BRIDGE_FIX","1",1);
    setenv("DISABLE_MUXLESS_STEAMVR_FIX_PATCHES","1",1);
    setenv("V3_DISABLE_LAYER","1",1);
    unsetenv("DISABLE_MUXLESS_STEAMVR_PATCHES");
    auto config=root.parent_path()/"patches";
    setenv("MUXLESS_STEAMVR_PATCH_CONFIG",config.c_str(),1);
    bool enabled=false;
    for(auto name:{"descriptor-arena","shader-compat","transfer-ring"}){
        std::ifstream file(config/(std::string(name)+".enabled"));std::string value;
        std::getline(file,value);enabled|=value=="1";
    }
    if(enabled)setenv("MUXLESS_STEAMVR_PATCHES","1",1);
    else unsetenv("MUXLESS_STEAMVR_PATCHES");
}
static void startLog(char**command) {
    const char *xdg=getenv("XDG_STATE_HOME"),*home=getenv("HOME");
    if(!home)return;
    auto runs=(xdg&&*xdg?fs::path(xdg):fs::path(home)/".local/state")/"wmr-gpu-bridge/runs";
    auto now=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    auto dir=runs/(std::to_string(now)+"-"+std::to_string(getpid()));fs::create_directories(dir);
    nlohmann::json info={{"version",MUXLESS_VR_BRIDGE_VERSION},{"pid",getpid()},{"command",command[0]}};
    {std::ofstream file(dir/"run.json");file<<info.dump(2)<<'\n';}
    int fd=open((dir/"runtime.log").c_str(),O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
    if(fd<0)throw std::runtime_error("Cannot open session log");
    if(dup2(fd,STDERR_FILENO)<0){close(fd);throw std::runtime_error("Cannot redirect session log");}close(fd);
    std::vector<fs::path> old;
    for(auto&e:fs::directory_iterator(runs))if(e.is_directory()&&!e.is_symlink()&&fs::exists(e.path()/"run.json"))old.push_back(e.path());
    std::sort(old.begin(),old.end());
    while(old.size()>3){std::error_code ec;fs::remove_all(old.front(),ec);old.erase(old.begin());}
}
int main(int argc,char**argv){try{
    if(argc<2||!strcmp(argv[1],"--help")){
        std::puts("Muxless VR Bridge " MUXLESS_VR_BRIDGE_VERSION "\nUsage: wmr-gpu-bridge --steam [ARG...]\n       wmr-gpu-bridge --command COMMAND [ARG...]\n       wmr-gpu-bridge COMMAND [ARG...]\n       wmr-gpu-bridge --toggle-patches [help | all | 1 | 2 | 3 | 4]\n       wmr-gpu-bridge --steamvr-tuning\n       wmr-gpu-bridge --room-setup-fix [status | apply | restore]\n       wmr-gpu-bridge --pipewire-audio-fix [status | apply | restore]\n       wmr-gpu-bridge --doctor|--verify|--logs|--uninstall\nSteamVR launch option: /absolute/path/to/wmr-gpu-bridge %command%");return argc<2?2:0;
    }
    if(!strcmp(argv[1],"--version")){std::puts(MUXLESS_VR_BRIDGE_VERSION);return 0;}
    auto root=installation();
    for(auto option:{"--doctor","--verify","--logs","--uninstall","--toggle-patches","-toggle-patches","--steamvr-tuning","--room-setup-fix","--pipewire-audio-fix"})if(!strcmp(argv[1],option)){
        std::string manager=(root/"muxless-vr-bridge-manager").string();argv[0]=const_cast<char*>(manager.c_str());execv(manager.c_str(),argv);throw std::runtime_error("Manager not installed; use the AppImage");
    }
    bool steam=!strcmp(argv[1],"--steam");
    int first=(!strcmp(argv[1],"--command")||!strcmp(argv[1],"--"))?2:1;
    if(!steam&&first>=argc)throw std::runtime_error("Missing command");
    if(!steam&&argv[first][0]=='-')throw std::runtime_error("Unknown option; use --help");
    if(!steam)startLog(argv+first); // Capture discovery failures, too.
    auto gpu=gpuLaunch::detect(root/"muxless-vr-bridge-probe");
    std::fprintf(stderr,"Muxless VR Bridge: GPU discovery %s\n",gpu.discovery.c_str());
    if(steam)gpuLaunch::requireDgpuSteam(gpu);
    activate(root,gpu);
    std::fprintf(stderr,"Muxless VR Bridge: requested render GPU %s (%s, UUID %s)\n",gpu.name.c_str(),gpu.selector.c_str(),gpu.uuid.c_str());
    if(steam){std::vector<char*>args{const_cast<char*>("steam")};for(int i=2;i<argc;i++)args.push_back(argv[i]);args.push_back(nullptr);execvp("steam",args.data());}
    else execvp(argv[first],argv+first);
    std::perror("Cannot launch command");return 127;
}catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: %s\n",e.what());return 1;}}
