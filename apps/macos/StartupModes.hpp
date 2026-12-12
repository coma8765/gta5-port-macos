#pragma once
#include <array>

struct StartupMode {
    const char *title;
    const char *prepare;
    const char *launch;
};

// Keep the first import as the default. Only the last choice opts into registration.
inline constexpr std::array startupModes{
    StartupMode{"5C · First import", "--prepare", "--execute"},
    StartupMode{"5D · Return from _init_env", "--prepare", "--execute-init-env"},
    StartupMode{"5D · Register atexit · Before DT_INIT", "--prepare-atexit", "--execute-atexit"},
};
