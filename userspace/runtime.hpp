// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Supported VR runtimes. Adding one is a directory under runtimes/ and an
// entry here; the first runtime that claims a launch prepares it.
#include "runtimes/monado/monado.hpp"
#include "runtimes/steamvr/steamvr.hpp"
inline constexpr Runtime runtimes[]{steamvr::runtime, monado::runtime};
