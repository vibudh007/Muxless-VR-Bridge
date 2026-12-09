// SPDX-License-Identifier: GPL-3.0-or-later
// The privileged surface accepts only a render-device fd (and, for --lease, a
// same-user socket). It opens one kernel-owned profile control and its root-owned
// baseline record, then permanently drops root.
#include "vr_profile.hpp"
#include "profile_protocol.hpp"
#include <vector>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/file.h>
#include <sys/syscall.h>
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434 // Same number on every architecture; older headers lack it.
#endif
#include <linux/magic.h>
#include <poll.h>
#include <grp.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <filesystem>
#include <stdexcept>
namespace fs=std::filesystem;
static volatile sig_atomic_t stopping=0;
static void stop(int){stopping=1;}
struct Fd {
    int value=-1;
    explicit Fd(int n=-1):value(n){}
    ~Fd(){if(value>=0)close(value);}
};
// Empty when the table cannot be read, for example during a GPU reset or
// suspend; parse() then reports no active profile.
static std::string readControl(int fd){
    char buffer[32768];ssize_t n;
    do{n=pread(fd,buffer,sizeof(buffer),0);}while(n<0&&errno==EINTR);
    return n>0&&n<ssize_t(sizeof(buffer))?std::string(buffer,static_cast<size_t>(n)):std::string();
}
static void select(int fd,int id,bool vr){
    auto text=std::to_string(id)+"\n";
    if(pwrite(fd,text.data(),text.size(),0)!=ssize_t(text.size()))
        throw std::runtime_error("Driver rejected VR profile request");
    if(vrProfile::parse(readControl(fd)).vrSelected!=vr)
        throw std::runtime_error("Driver did not retain requested profile");
}
// The pre-VR profile, kept while VR is owned so that a later service can
// restore it after this one is killed. It lives in /run (tmpfs, cleared at boot
// like the driver state), root-owned and opened before root is dropped, so no
// user can choose the profile it restores, and it outlives the user's session.
// Best effort: without it, only a killed service loses its baseline.
struct Baseline {
    Fd file;
    void open(dev_t device){ // As root.
        if(mkdir("/run/muxless-vr-profile",0755)&&errno!=EEXIST)return;
        Fd dir(::open("/run/muxless-vr-profile",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));struct stat st{};
        if(dir.value<0||fstat(dir.value,&st)||st.st_uid!=0||(st.st_mode&0022))return;
        const auto name=std::to_string(major(device))+"-"+std::to_string(minor(device));
        file.value=openat(dir.value,name.c_str(),O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0644);
        if(file.value>=0&&(fstat(file.value,&st)||st.st_uid!=0||!S_ISREG(st.st_mode))){close(file.value);file.value=-1;}
    }
    int load()const{
        char text[8]{};
        if(file.value<0||pread(file.value,text,sizeof(text)-1,0)<=0)return -1;
        char*end;const long id=strtol(text,&end,10);
        return end!=text&&*end=='\n'&&id>=0&&id<=65535?int(id):-1;
    }
    void save(int id)const{
        const auto text=std::to_string(id)+"\n";
        if(file.value>=0&&!ftruncate(file.value,0))(void)!pwrite(file.value,text.data(),text.size(),0);
    }
    void clear()const{if(file.value>=0)(void)!ftruncate(file.value,0);}
};
static void drop(uid_t uid,gid_t gid){
    if(geteuid()==0&&setgroups(0,nullptr))throw std::runtime_error("Cannot drop groups");
    if(setresgid(gid,gid,gid)||setresuid(uid,uid,uid))throw std::runtime_error("Cannot drop privileges");
}
static void reply(char result){(void)send(STDIN_FILENO,&result,1,MSG_NOSIGNAL);}
int main(int argc,char**argv){
    int restore=-1,vr=-1;Fd control;bool owns=false;Baseline baseline;
    // Returns VR to the baseline. False while the driver state is unreadable;
    // the saved baseline then stays for a later round or the next service.
    auto release=[&]{
        const auto now=vrProfile::parse(readControl(control.value));
        if(!now.vrSelected&&now.current<0)return false;
        if(now.vrSelected){select(control.value,restore,false);std::fprintf(stderr,"Muxless VR profile: restored profile %d\n",restore);}
        baseline.clear();owns=false;return true;
    };
    try{
        signal(SIGPIPE,SIG_IGN);
        // Stop requests are taken only while waiting, so none is lost between
        // the `stopping` check and the wait. SIGHUP (session end) stops too.
        sigset_t blocked,waiting;sigemptyset(&blocked);
        for(int s:{SIGTERM,SIGINT,SIGHUP})sigaddset(&blocked,s);
        sigprocmask(SIG_BLOCK,&blocked,&waiting);
        for(int s:{SIGTERM,SIGINT,SIGHUP}){sigdelset(&waiting,s);signal(s,stop);}
        // --lease: serves the caller's socket on stdin, then exits.
        // --serve: started by the host launcher before Steam, whose sandbox
        // ignores setuid; serves compositor leases on the launcher's session
        // endpoint until the launcher's process (Steam after exec) exits.
        const bool serve=argc==2&&!strcmp(argv[1],"--serve");
        if(argc!=2||(!serve&&strcmp(argv[1],"--lease")))throw std::runtime_error("Expected --lease or --serve");
        uid_t uid=getuid();gid_t gid=getgid();
        if(serve){ // Replies go to the lease socket on stdin; a service has none.
            const int none=open("/dev/null",O_RDONLY|O_CLOEXEC);
            if(none<0||dup2(none,STDIN_FILENO)<0)throw std::runtime_error("Cannot detach standard input");
            if(none!=STDIN_FILENO)close(none);
        }else{
            ucred peer{};socklen_t size=sizeof(peer);int type=0;socklen_t typeSize=sizeof(type);
            if(getsockopt(0,SOL_SOCKET,SO_TYPE,&type,&typeSize)||type!=SOCK_SEQPACKET||
               getsockopt(0,SOL_SOCKET,SO_PEERCRED,&peer,&size)||peer.uid!=uid)
                throw std::runtime_error("Expected a same-user lease socket");
        }
        // Only a caller that could open the render node for use may lease it;
        // an O_PATH descriptor grants no device access.
        struct stat render{};const int flags=fcntl(3,F_GETFL);
        if(flags<0||(flags&O_PATH)||(flags&O_ACCMODE)!=O_RDWR||fstat(3,&render)||!S_ISCHR(render.st_mode))
            throw std::runtime_error("Expected a read-write render-device fd 3");
        auto sys=fs::path("/sys/dev/char")/(std::to_string(major(render.st_rdev))+":"+std::to_string(minor(render.st_rdev)));
        auto node=fs::canonical(sys);
        if(node.filename().string().rfind("renderD",0)!=0||fs::canonical(sys/"subsystem")!="/sys/class/drm")
            throw std::runtime_error("Fd 3 is not a DRM render node");
        auto device=fs::canonical(sys/"device");
        auto path=device/"pp_power_profile_mode";
        // Absence is a normal unsupported capability, never a reason to force clocks.
        control.value=open(path.c_str(),O_RDWR|O_CLOEXEC|O_NOFOLLOW);
        if(control.value<0){int saved=errno;drop(uid,gid);reply(saved==ENOENT?'N':saved==EACCES?'P':'E');return saved==ENOENT?0:1;}
        struct stat st{};struct statfs filesystem{};
        if(fstat(control.value,&st)||st.st_uid!=0||!S_ISREG(st.st_mode)||
           fstatfs(control.value,&filesystem)||filesystem.f_type!=SYSFS_MAGIC)
            throw std::runtime_error("Profile control is not kernel-owned sysfs");
        if(flock(control.value,LOCK_EX|LOCK_NB)){
            drop(uid,gid);reply('B');return 0;
        }
        const auto deviceId=render.st_rdev;
        baseline.open(deviceId);
        close(3);drop(uid,gid);
        const auto profiles=vrProfile::parse(readControl(control.value));
        if(profiles.vr<0||profiles.currentName=="CUSTOM"){reply('N');return 0;}
        if(!profiles.vrSelected&&profiles.current<0)throw std::runtime_error("Driver did not identify its active profile");
        vr=profiles.vr;
        // VR still selected with a saved baseline: a service owning it was killed.
        if(!profiles.vrSelected)baseline.clear();
        else if(const int saved=baseline.load();saved>=0&&saved!=vr&&saved!=profiles.custom){restore=saved;owns=true;}
        Fd launcher,listener;
        if(serve){
            launcher.value=int(syscall(SYS_pidfd_open,getppid(),0));
            const auto address=vrProfile::address(deviceId);
            listener.value=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
            if(launcher.value<0)throw std::runtime_error("Cannot watch the launching session");
            if(!address.size||listener.value<0||bind(listener.value,reinterpret_cast<const sockaddr*>(&address.value),address.size)||listen(listener.value,16))
                throw std::runtime_error("Cannot establish GPU profile lease endpoint");
            // Detach the unprivileged service; the launcher continues into Steam.
            const auto service=fork();
            if(service<0)throw std::runtime_error("Cannot start VR profile lease service");
            if(service>0)return 0;
            if(setsid()<0)throw std::runtime_error("Cannot detach VR profile service");
        }
        std::vector<int> clients;
        if(!serve){
            clients.push_back(STDIN_FILENO);
            if(send(0,"A",1,MSG_NOSIGNAL)!=1)stopping=1;
        }
        while(!stopping&&(serve||!clients.empty())){
            // Idle (no lease, nothing owned) needs no driver state at all.
            // A driver that refuses or misreports (GPU reset, suspend) is retried
            // next round; it never ends the service.
            if(owns||!clients.empty())try{
                const auto observed=vrProfile::parse(readControl(control.value));
                if(observed.currentName=="CUSTOM"){
                    if(owns)std::fputs("Muxless VR profile: preserving external custom profile\n",stderr);
                    owns=false;baseline.clear();if(!serve)return 0;
                }else if(!clients.empty()&&!observed.vrSelected&&observed.current>=0){
                    // Engage, or renew after another tuning service reapplied a
                    // default; the latest external setting becomes the baseline.
                    restore=observed.current;baseline.save(restore);owns=true;select(control.value,vr,true);
                    std::fprintf(stderr,"Muxless VR profile: selected driver VR profile %d; previous=%d\n",vr,restore);
                }else if(clients.empty())release(); // An unreadable table retries next round.
            }catch(const std::exception&e){std::fprintf(stderr,"Muxless VR profile: %s; retrying\n",e.what());}
            std::vector<pollfd> sockets{{listener.value,POLLIN,0},{launcher.value,POLLIN,0}};
            for(int fd:clients)sockets.push_back({fd,POLLIN,0});
            // The driver offers no change notification, so while a lease is open
            // (or a restore is pending) the table is rechecked once a second.
            // Otherwise the service sleeps until a client or the launcher acts.
            const timespec second{1,0};
            int result=ppoll(sockets.data(),sockets.size(),owns||!clients.empty()?&second:nullptr,&waiting);
            if(result<0){if(errno==EINTR)continue;break;}
            if(sockets[1].revents)break;
            for(size_t i=clients.size();i>0;--i)if(sockets[i+1].revents){
                close(clients[i-1]);clients.erase(clients.begin()+i-1);
            }
            if(sockets[0].revents&POLLIN){
                int fd;
                while((fd=accept4(listener.value,nullptr,nullptr,SOCK_CLOEXEC|SOCK_NONBLOCK))>=0){
                    ucred incoming{};socklen_t length=sizeof(incoming);
                    if(clients.size()<128&&!getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&incoming,&length)&&incoming.uid==uid&&send(fd,"A",1,MSG_NOSIGNAL)==1)
                        clients.push_back(fd);
                    else close(fd);
                }
            }
        }
        if(owns&&!release())std::fputs("Muxless VR profile: driver state unreadable; baseline kept for the next session\n",stderr);
        return 0;
    }catch(const std::exception&e){
        if(owns&&control.value>=0){try{release();}catch(...){std::fputs("Muxless VR profile: restoration failed\n",stderr);}}
        reply('E');std::fprintf(stderr,"Muxless VR profile: %s\n",e.what());return 1;
    }
}
