// SPDX-License-Identifier: GPL-3.0-or-later
#include <unistd.h>
#include <cerrno>
#include <fcntl.h>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <string_view>
#include <vector>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/random.h>
#include <csignal>
#include <chrono>
#include <thread>
#include "version.hpp"
#include "runtime.hpp"
#include "modules/gpu/gpu_launch.hpp"
#include "modules/logging/logging.hpp"
#include "modules/process.hpp"
#include "modules/sysinfo/sysinfo.hpp"
#include "modules/profile/profile_protocol.hpp"
#include "modules/profile/vr_profile.hpp"
namespace fs = std::filesystem;
static fs::path installation() {
    char path[4096];auto n=readlink("/proc/self/exe",path,sizeof(path)-1);
    if(n<0||n>=ssize_t(sizeof(path)-1))throw std::runtime_error("Cannot locate launcher");
    path[n]=0;
    return fs::path(path).parent_path().parent_path()/"lib/wmr-gpu-bridge"/MUXLESS_VR_BRIDGE_VERSION;
}
// Layers from earlier releases stay off until the removal protocol no longer
// needs these switches; only this package's core and patches may load.
constexpr const char*legacyLayerSwitches[]{"DISABLE_MUXLESS_MINIMAL","DISABLE_WMR_GPU_BRIDGE","DISABLE_STEAMVR_RUNTIME_PATCHES",
    "DISABLE_MUXLESS_BRIDGE_FIX","DISABLE_MUXLESS_STEAMVR_FIX_PATCHES","V3_DISABLE_LAYER"};
// A wrapper that execs the command leaves its children to whatever the command
// becomes, and Steam's reaper waits for all of them. With a companion service
// this process stays the one its caller waits on: the command runs as its
// child, termination requests reach the command, and the companion stops when
// the command ends.
static int runWith(char**command,pid_t companion=0){
    sigset_t watched,old;sigemptyset(&watched);
    for(int s:{SIGCHLD,SIGINT,SIGTERM,SIGHUP,SIGQUIT})sigaddset(&watched,s);
    std::signal(SIGCHLD,SIG_DFL);sigprocmask(SIG_BLOCK,&watched,&old);
    const pid_t child=fork();
    if(!child){sigprocmask(SIG_SETMASK,&old,nullptr);execvp(command[0],command);std::perror("Cannot launch command");_exit(127);}
    int status=127<<8;
    if(child<0)std::perror("Cannot launch command");
    for(int signal;child>0;)
        if((signal=sigwaitinfo(&watched,nullptr))==SIGCHLD){if(waitpid(child,&status,WNOHANG)==child)break;}
        else if(signal>0)kill(child,signal);
    if(companion>0){
        kill(companion,SIGTERM);
        for(int i=0;i<100&&waitpid(companion,nullptr,WNOHANG)==0;i++)std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if(waitpid(companion,nullptr,WNOHANG)==0){kill(companion,SIGKILL);waitpid(companion,nullptr,0);}
    }
    return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
}
static void activate(const gpuLaunch::Plan&gpu) {
    gpuLaunch::apply(gpu);
    unsetenv("MUXLESS_MINIMAL");
    if(setenv("V3_ENABLE_LAYER","1",1))
        throw std::runtime_error("Cannot configure the Vulkan bridge");
    for(auto name:legacyLayerSwitches)setenv(name,"1",1);
    unsetenv("DISABLE_MUXLESS_VR_BRIDGE");
    unsetenv("MUXLESS_STEAMVR_PATCHES"); // Only a runtime that claims the launch enables its patches.
}
// Selecting the GPU's VR power profile needs root, and runtime sandboxes such
// as Steam's ignore setuid. So the host-side launcher starts the authorized
// helper's service before the runtime starts; the bridge's session beacon
// connects to it through the endpoint exported here, and the service exits
// with this launcher (or with the command it execs into). When a service
// already holds the GPU, a second one backs off on its policy lock.
// One service serves each GPU, and its endpoint is random so no other user can
// claim the name. It is kept in the user's private runtime directory, so a
// later launcher joins the running service instead of being refused by it.
static std::string endpointName(const char*token,dev_t device){
    return "muxless-vr-profile-v2:"+std::string(token)+":"+std::to_string(major(device))+":"+std::to_string(minor(device));
}
static fs::path endpointRecord(dev_t device){
    const char*dir=getenv("XDG_RUNTIME_DIR");
    return fs::path(dir&&*dir?dir:"/run/user/"+std::to_string(getuid()))/
           ("muxless-vr-profile-"+std::to_string(major(device))+"-"+std::to_string(minor(device))+".endpoint");
}
static void startProfileService(const gpuLaunch::Plan&gpu){
    // Opting out also leaves an outer launcher's service unjoined.
    if(const char*v=getenv("MUXLESS_VR_PROFILE");v&&!strcmp(v,"0")){unsetenv(vrProfile::endpointVariable);return;}
    const auto&s=gpu.selector; // pci-DDDD_BB_DD_F
    if(!vrProfile::helperTrusted()||s.size()!=16||s.compare(0,4,"pci-"))return;
    const auto device="/sys/bus/pci/devices/"+s.substr(4,4)+":"+s.substr(9,2)+":"+s.substr(12,2)+"."+s.substr(15);
    std::ifstream table(device+"/pp_power_profile_mode");
    if(vrProfile::parse({std::istreambuf_iterator<char>(table),{}}).vr<0){
        std::fputs("Muxless VR profile: driver exposes no named VR mode; unchanged\n",stderr);return;
    }
    const auto node="/dev/dri/by-path/pci-"+s.substr(4,4)+":"+s.substr(9,2)+":"+s.substr(12,2)+"."+s.substr(15)+"-render";
    struct stat renderStat{};
    if(stat(node.c_str(),&renderStat))return;
    const auto record=endpointRecord(renderStat.st_rdev);
    // An outer launcher's endpoint stays: its service keeps serving this session.
    if(vrProfile::validEndpoint(getenv(vrProfile::endpointVariable)))return;
    std::string recorded;std::getline(std::ifstream(record),recorded);
    if(vrProfile::validEndpoint(recorded.c_str())&&process::listening("@"+endpointName(recorded.c_str(),renderStat.st_rdev))){
        setenv(vrProfile::endpointVariable,recorded.c_str(),1);
        std::fputs("Muxless VR profile: joined the running service\n",stderr);return;
    }
    unsigned char random[vrProfile::endpointLength/2];char token[vrProfile::endpointLength+1];
    if(getrandom(random,sizeof(random),0)!=ssize_t(sizeof(random)))return;
    for(size_t i=0;i<sizeof(random);i++)std::snprintf(token+2*i,3,"%02x",random[i]);
    if(setenv(vrProfile::endpointVariable,token,1))return;
    const int render=open(node.c_str(),O_RDWR|O_CLOEXEC);
    if(render<0){unsetenv(vrProfile::endpointVariable);return;}
    const pid_t child=fork();
    if(!child){
        // The helper expects the render node as fd 3, open across exec.
        if(render==3?fcntl(3,F_SETFD,0)==0:dup2(render,3)==3)
            execl(vrProfile::helperPath,vrProfile::helperPath,"--serve",nullptr);
        _exit(127);
    }
    close(render);
    if(child>0)while(waitpid(child,nullptr,0)<0&&errno==EINTR){}
    if(!process::listening("@"+endpointName(token,renderStat.st_rdev)))unsetenv(vrProfile::endpointVariable);
    else{
        const auto temporary=record.string()+"."+std::to_string(getpid());
        const int fd=open(temporary.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
        if(fd>=0){const bool written=write(fd,token,strlen(token))==ssize_t(strlen(token));close(fd);
            if(!written||rename(temporary.c_str(),record.c_str()))unlink(temporary.c_str());}
    }
}
int main(int argc,char**argv){try{
    std::signal(SIGCHLD,SIG_DFL); // An inherited SIG_IGN would reap the companion behind our back.
    if(argc<2||!strcmp(argv[1],"--help")){
        std::puts("Muxless VR Bridge " MUXLESS_VR_BRIDGE_VERSION "\nUsage: wmr-gpu-bridge --steam [ARG...]\n       wmr-gpu-bridge --command COMMAND [ARG...]\n       wmr-gpu-bridge COMMAND [ARG...]\n       wmr-gpu-bridge --toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9]\n       wmr-gpu-bridge --steamvr-tuning\n       wmr-gpu-bridge --room-setup-fix [status | restore]\n       wmr-gpu-bridge --pipewire-audio-fix [status | restore]\n       wmr-gpu-bridge --doctor|--verify|--logs|--uninstall\nSteamVR launch option: /absolute/path/to/wmr-gpu-bridge %command%");return argc<2?2:0;
    }
    if(!strcmp(argv[1],"--version")){std::puts(MUXLESS_VR_BRIDGE_VERSION);return 0;}
    // A runtime module's hop into a runtime container: drop the variables it
    // meant for the host side only, then become the command.
    if(!strcmp(argv[1],"--container-env")&&argc>3){
        if(const char*names=getenv("MUXLESS_HOST_ONLY_ENV"))
            for(std::string_view rest=names;!rest.empty();){
                const auto end=std::min(rest.find(':'),rest.size());
                unsetenv(std::string(rest.substr(0,end)).c_str());
                rest.remove_prefix(std::min(end+1,rest.size()));
            }
        unsetenv("MUXLESS_HOST_ONLY_ENV");
        execvp(argv[3],argv+3);std::perror("Cannot launch command");return 127;
    }
    auto root=installation();
    for(auto option:{"--doctor","--verify","--logs","--uninstall","--toggle-patches","-toggle-patches","--steamvr-tuning","--room-setup-fix","--pipewire-audio-fix"})if(!strcmp(argv[1],option)){
        std::string manager=(root/"muxless-vr-bridge-manager").string();argv[0]=const_cast<char*>(manager.c_str());execv(manager.c_str(),argv);throw std::runtime_error("Manager not installed; use the AppImage");
    }
    bool steam=!strcmp(argv[1],"--steam");
    int first=(!strcmp(argv[1],"--command")||!strcmp(argv[1],"--"))?2:1;
    if(!steam&&first>=argc)throw std::runtime_error("Missing command");
    if(!steam&&argv[first][0]=='-')throw std::runtime_error("Unknown option; use --help");
    // SteamVR's compositor is started by the Steam client and inherits its
    // environment, so --steam exports the log directory too. The client's
    // own output stays on its stderr.
    logging::start(argv+first,!steam); // Capture discovery failures, too.
    auto gpu=gpuLaunch::detect(root/"muxless-vr-bridge-probe");
    std::fprintf(stderr,"Muxless VR Bridge: GPU discovery %s\n",gpu.discovery.c_str());
    try{for(const auto&g:sysinfo::gpus())std::fprintf(stderr,"Muxless VR Bridge: system %s\n",sysinfo::describe(g).c_str());}
    catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: system facts unavailable: %s\n",e.what());}
    activate(gpu);
    std::fprintf(stderr,"Muxless VR Bridge: requested render GPU %s (%s, UUID %s)\n",gpu.name.c_str(),gpu.selector.c_str(),gpu.uuid.c_str());
    // Before the runtime module: a service it starts holds the profile too.
    startProfileService(gpu);
    std::vector<char*>command(argv+(steam?argc:first),argv+argc+1);
    const Launch launch{root,gpu,steam,fs::read_symlink("/proc/self/exe"),command};
    const auto runtime=std::find_if(std::begin(runtimes),std::end(runtimes),[&](const Runtime&r){return r.claims(launch);});
    std::fprintf(stderr,"Muxless VR Bridge: runtime %s\n",runtime!=std::end(runtimes)?runtime->id:"none claimed; generic launch");
    // A runtime module that fails leaves the launch generic rather than stopping it.
    // Files a launcher that died left changed are put back first.
    published::recover();
    Prepared prepared;
    if(runtime!=std::end(runtimes))try{prepared=runtime->prepare(launch);}
    catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: runtime %s setup failed (%s); launching unchanged\n",runtime->id,e.what());}
    if(prepared.companion>0||prepared.published){
        const int status=runWith(command.data(),prepared.companion);
        if(prepared.published)published::restore();
        return status;
    }
    if(steam){std::vector<char*>args{const_cast<char*>("steam")};for(int i=2;i<argc;i++)args.push_back(argv[i]);args.push_back(nullptr);execvp("steam",args.data());}
    else execvp(command[0],command.data());
    std::perror("Cannot launch command");return 127;
}catch(const std::exception&e){std::fprintf(stderr,"Muxless VR Bridge: %s\n",e.what());return 1;}}
