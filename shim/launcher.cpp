// SPDX-License-Identifier: GPL-3.0-or-later
#include <unistd.h>
#include <cerrno>
#include <fcntl.h>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <algorithm>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/random.h>
#include "version.hpp"
#include "gpu_launch.hpp"
#include "../runtime/profile_protocol.hpp"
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
    for(auto name:{"descriptor-arena","shader-compat","transfer-ring","shared-resource-release","overlay-texture-release","room-setup-exit","input-high-water-mark"}){
        std::ifstream file(config/(std::string(name)+".enabled"));std::string value;
        std::getline(file,value);enabled|=value=="1";
    }
    if(enabled)setenv("MUXLESS_STEAMVR_PATCHES","1",1);
    else unsetenv("MUXLESS_STEAMVR_PATCHES");
}
// Selecting the GPU's VR power profile needs root, and Steam's sandbox ignores
// setuid. So the host-side launcher starts the authorized helper's service
// before Steam or SteamVR's container; the bridge leases it from inside
// SteamVR through the session endpoint exported here, and the service exits
// with the process this launcher becomes. When a service already holds the
// GPU, a second one backs off on its policy lock.
static void startProfileService(const gpuLaunch::Plan&gpu){
    if(const char*v=getenv("MUXLESS_VR_PROFILE");v&&!strcmp(v,"0"))return;
    const auto&s=gpu.selector; // pci-DDDD_BB_DD_F
    if(!vrProfile::helperTrusted()||s.size()!=16||s.compare(0,4,"pci-"))return;
    // An outer launcher's endpoint stays: its service keeps serving this session.
    if(!vrProfile::validEndpoint(getenv(vrProfile::endpointVariable))){
        unsigned char random[vrProfile::endpointLength/2];char token[vrProfile::endpointLength+1];
        if(getrandom(random,sizeof(random),0)!=ssize_t(sizeof(random)))return;
        for(size_t i=0;i<sizeof(random);i++)std::snprintf(token+2*i,3,"%02x",random[i]);
        if(setenv(vrProfile::endpointVariable,token,1))return;
    }
    const auto node="/dev/dri/by-path/pci-"+s.substr(4,4)+":"+s.substr(9,2)+":"+s.substr(12,2)+"."+s.substr(15)+"-render";
    const int render=open(node.c_str(),O_RDWR|O_CLOEXEC);
    if(render<0)return;
    const pid_t child=fork();
    if(!child){
        // The helper expects the render node as fd 3, open across exec.
        if(render==3?fcntl(3,F_SETFD,0)==0:dup2(render,3)==3)
            execl(vrProfile::helperPath,vrProfile::helperPath,"--serve",nullptr);
        _exit(127);
    }
    close(render);
    if(child>0)while(waitpid(child,nullptr,0)<0&&errno==EINTR){}
}
// A missing log never stops SteamVR: the launch continues on the inherited stderr.
static void startLog(char**command) {
    fs::path runs;
    try{
        const char *xdg=getenv("XDG_STATE_HOME"),*home=getenv("HOME");
        if(!(xdg&&*xdg)&&!home)throw std::runtime_error("HOME unset");
        runs=(xdg&&*xdg?fs::path(xdg):fs::path(home)/".local/state")/"wmr-gpu-bridge/runs";
        auto now=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        auto dir=runs/(std::to_string(now)+"-"+std::to_string(getpid()));fs::create_directories(dir);
        nlohmann::json info={{"version",MUXLESS_VR_BRIDGE_VERSION},{"pid",getpid()},{"command",command[0]}};
        {std::ofstream file(dir/"run.json");file<<info.dump(2)<<'\n';if(!file)throw std::runtime_error("Cannot write "+(dir/"run.json").string());}
        int fd=open((dir/"runtime.log").c_str(),O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
        if(fd<0)throw std::runtime_error("Cannot open session log");
        if(dup2(fd,STDERR_FILENO)<0){close(fd);throw std::runtime_error("Cannot redirect session log");}close(fd);
    }catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: running without a session log: %s\n",e.what());return;}
    // Keep the newest runs. A failure here only leaves older logs behind.
    std::error_code ec;std::vector<fs::path> old;
    for(fs::directory_iterator it(runs,ec),end;!ec&&it!=end;it.increment(ec))
        if(it->is_directory(ec)&&!it->is_symlink(ec)&&fs::exists(it->path()/"run.json",ec))old.push_back(it->path());
    std::sort(old.begin(),old.end());
    for(size_t i=0;i+3<old.size();i++)fs::remove_all(old[i],ec);
}
int main(int argc,char**argv){try{
    if(argc<2||!strcmp(argv[1],"--help")){
        std::puts("Muxless VR Bridge " MUXLESS_VR_BRIDGE_VERSION "\nUsage: wmr-gpu-bridge --steam [ARG...]\n       wmr-gpu-bridge --command COMMAND [ARG...]\n       wmr-gpu-bridge COMMAND [ARG...]\n       wmr-gpu-bridge --toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9]\n       wmr-gpu-bridge --steamvr-tuning\n       wmr-gpu-bridge --room-setup-fix [status | restore]\n       wmr-gpu-bridge --pipewire-audio-fix [status | restore]\n       wmr-gpu-bridge --doctor|--verify|--logs|--uninstall\nSteamVR launch option: /absolute/path/to/wmr-gpu-bridge %command%");return argc<2?2:0;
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
    startProfileService(gpu);
    if(steam){std::vector<char*>args{const_cast<char*>("steam")};for(int i=2;i<argc;i++)args.push_back(argv[i]);args.push_back(nullptr);execvp("steam",args.data());}
    else{
        // This path wraps SteamVR (its launch option), not games. Wine-based
        // headset driver hosts otherwise log every stub call at high rates.
        // Proton already defaults games to this; an explicit value is kept.
        setenv("WINEDEBUG","-all",0);
        execvp(argv[first],argv+first);
    }
    std::perror("Cannot launch command");return 127;
}catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: %s\n",e.what());return 1;}}
