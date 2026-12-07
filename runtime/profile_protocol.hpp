// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace vrProfile {
// The installer's root step places the setuid helper here; no user can
// replace it or its directory.
inline constexpr const char*helperPath="/usr/local/libexec/muxless-vr-bridge/muxless-vr-profile";
inline bool helperTrusted(){
    struct stat st{};
    return !stat(helperPath,&st)&&S_ISREG(st.st_mode)&&st.st_uid==0&&(st.st_mode&S_ISUID)&&!(st.st_mode&0022);
}
// The launcher exports a random session endpoint before it starts the helper's
// service and Steam. Only processes given the name can reach or squat it.
inline constexpr const char*endpointVariable="MUXLESS_VR_PROFILE_ENDPOINT";
inline constexpr size_t endpointLength=32; // Hex of 128 random bits.
inline bool validEndpoint(const char*token){
    return token&&strlen(token)==endpointLength&&strspn(token,"0123456789abcdef")==endpointLength;
}
struct Address {sockaddr_un value{};socklen_t size=0;}; // size 0: no valid endpoint in the environment.
inline Address address(dev_t device){
    Address a;const char*token=getenv(endpointVariable);
    if(!validEndpoint(token))return a;
    a.value.sun_family=AF_UNIX;
    const int length=std::snprintf(a.value.sun_path+1,sizeof(a.value.sun_path)-1,
        "muxless-vr-profile-v2:%s:%u:%u",token,major(device),minor(device));
    a.size=static_cast<socklen_t>(offsetof(sockaddr_un,sun_path)+1+length);return a;
}
}
