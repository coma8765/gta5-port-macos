"""Reviewed descriptors for live_profile::Through::video_out. No guest dispatch."""
from typing import NamedTuple


class Identity(NamedTuple):
    dependency: str
    module: str
    library: str
    abi: int
    version: str
    kind: str
    nid: str


FAMILIES = {
    "System": ("libSceUserService", "libSceSystemService", "libSceNpGameIntent",
               "libSceSysmodule", "libSceRtc"),
    "libc and kernel": ("libc", "libkernel"),
    "AGC": ("libSceAgc",),
    "Driver and display": ("libSceAgcDriver", "libSceVideoOut"),
    "Audio and input": ("libSceNgs2", "libSceAudioOut", "libScePad"),
    "Data and dialogs": ("libSceNpUniversalDataSystem", "libSceSaveData_native",
                         "libSceSaveDataDialog", "libSceCommonDialog"),
}
OWNER = {module: owner for owner, modules in FAMILIES.items() for module in modules}


def function(module, nid):
    return Identity(module + ".prx", module, module, 0x209, "257/1", "function", nid)


# The profile binds two libc functions for eager backing as well as PLT use.
# Neither provides a callable implementation.
TRAPS = 0x70000000
BACKING = {
    function("libc", "gQX+4GDQjpM"): TRAPS + 1,
    function("libc", "tIhsqj0qsFE"): TRAPS + 2,
}
NAMES = {
    function("libSceUserService", "j3YMu1MVNNo"): ("sceUserServiceInitialize", "src/services/user_service.hpp"),
    function("libScePad", "hv1luiJrqQM"): ("scePadInit", "docs/legacy/plan/ps5-macos-platform/STEP5D.md"),
}


def service(module, nid, offset, name, signature, allowed, result, effects, evidence,
            policy="session_model", tests="native_boundary.cpp"):
    return function(module, nid), dict(
        trap=TRAPS + offset, name=name, policy=policy, signature=signature,
        allowed_inputs=allowed, return_convention=result, side_effects=effects,
        evidence="src/services/" + evidence, tests="tests/runtime/" + tests)


SERVICES = [
    service("libc", "bzQExy189ZI", 3, "_init_env", "void()",
            "checked startup slot and return frame", "RET preserving registers",
            "none in this startup path", "init_env.cpp", "successful_stub"),
    service("libc", "8G2LB+A3rzg", 16, "atexit", "int(callback)",
            "expected non-null callback and frame", "EAX 0 or -1 at capacity",
            "append callback on success", "atexit.cpp"),
    service("libc", "1D0H2KNjshE", 32, "powf", "float(float,float)",
            "positive finite base, finite exponent and result", "XMM0 float",
            "no guest writes", "constructors.cpp", "implemented_service", "constructor_services.hpp"),
    service("libc", "8zTFvBIAIN8", 34, "memset", "ptr(ptr,int,size_t)",
            "writable destination, at most 1 MiB", "RAX destination",
            "fill with low byte", "constructors.cpp", "implemented_service", "constructor_services.hpp"),
    service("libc", "tsvEmnenz48", 36, "__cxa_atexit", "int(callback,ptr,ptr)",
            "non-null destructor, capacity 1024", "EAX 0",
            "record destructor", "constructors.cpp", tests="constructor_services.hpp"),
    service("libc", "YaHc3GS7y7g", 38, "_Mtx_init", "int(ptr,int)",
            "writable eight-byte output, type 2, capacity 1024", "EAX 0",
            "store session handle", "constructors.cpp", tests="constructor_services.hpp"),
    service("libSceNpGameIntent", "m87BHxt-H60", 40, "sceNpGameIntentInitialize", "int(ptr)",
            "first call, null or supported 40-byte record", "EAX 0 or 0x80553804 for null",
            "mark session initialized on success", "game_intent.hpp"),
    service("libSceVideoOut", "Up36PTk687E", 42, "sceVideoOutOpen", "int(int,int,int,ptr)",
            "first call (255,0,0,null)", "EAX 1",
            "open virtual session port", "video_out.hpp"),
]


def registry(services):
    by_identity = {}
    occupied = set(BACKING.values())
    for key, desc in services:
        if key in by_identity or key in BACKING or key in NAMES:
            raise ValueError("duplicate handler or ambiguous name")
        if not all(desc.get(field) for field in ("name", "signature", "allowed_inputs",
                                                 "return_convention", "side_effects", "evidence", "tests")):
            raise ValueError("incomplete service contract")
        if desc["policy"] not in ("session_model", "implemented_service", "successful_stub", "error_stub"):
            raise ValueError("invalid callable policy")
        address = desc["trap"]
        stub = range(address, address + (5 if desc["name"] == "atexit" else 2))
        if not occupied.isdisjoint(stub):
            raise ValueError("trap collision")
        occupied.update(stub)
        by_identity[key] = desc
    return by_identity
