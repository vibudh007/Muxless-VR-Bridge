// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../../../core/session.hpp"
#include <sys/stat.h>
namespace vrProfile {
// The installer's root step places the setuid helper here; no user can
// replace it or its directory.
inline constexpr const char*helperPath="/usr/local/libexec/muxless-vr-bridge/muxless-vr-profile";
inline bool helperTrusted(){
    struct stat st{};
    return !stat(helperPath,&st)&&S_ISREG(st.st_mode)&&st.st_uid==0&&(st.st_mode&S_ISUID)&&!(st.st_mode&0022);
}
// The session endpoint and its address are defined by the core.
using muxlessSession::endpointVariable;
using muxlessSession::endpointLength;
using muxlessSession::validEndpoint;
using muxlessSession::address;
}
