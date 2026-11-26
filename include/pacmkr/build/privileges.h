#pragma once

#include "pacmkr/core/error.h"
#include <unistd.h>

namespace pacmkr::build {

/// PKGBUILD evaluation is arbitrary code execution, including metadata queries.
/// Never infer a build identity from environment variables or chown user trees.
inline void require_unprivileged() {
    if (getuid() == 0 || geteuid() == 0 || getuid() != geteuid())
        throw package_error("Refusing to evaluate or build a PKGBUILD with root privileges. "
                            "Run pacmkr as a normal user without sudo; "
                            "only package transactions request sudo.");
}

} // namespace pacmkr::build
