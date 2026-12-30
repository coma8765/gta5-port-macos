#pragma once
#include "scoped_extensions.hpp"
#include <tuple>

#include "services/batch1.hpp"
#include "services/batch2.hpp"
#include "services/batch3.hpp"
#include "services/batch4.hpp"
#include "services/batch5.hpp"
#include "services/batch6.hpp"

namespace ps5::runtime::live_profile {
struct BatchImport {
    unsigned group;
    std::string_view module, library, nid;
    uint16_t module_version;
};
// Stable trap order. Existing terminal traps retain ownership.
inline constexpr BatchImport batch_imports[] = {
    {1, "libkernel.prx", "libkernel", "-2IRUCO--PM", 257},
    {1, "libkernel.prx", "libSceCoredump", "32KQRUK13kI", 257},
    {1, "libkernel.prx", "libSceCoredump", "dei8oUx6DbU", 257},
    {1, "libkernel.prx", "libSceCoredump", "DoKHmUw1yiQ", 257},
    {1, "libSceSystemService.prx", "libSceSystemService", "XbbJC3E+L5M", 257},
    {1, "libkernel.prx", "libkernel", "nKWi-N2HBV4", 257},
    {1, "libSceRtc.prx", "libSceRtc", "bDEVVP4bTjQ", 257},
    {1, "libSceRtc.prx", "libSceRtc", "BtqmpTRXHgk", 257},
    {1, "libSceRtc.prx", "libSceRtc", "8lfvnRMqwEM", 257},
    {1, "libkernel.prx", "libSceCoredump", "8zLSfEfW5AU", 257},
    {1, "libkernel.prx", "libkernel", "iKJMWrAumPE", 257},
    {1, "libkernel.prx", "libkernel", "FJmglmTMdr4", 257},
    {1, "libkernel.prx", "libkernel", "1j3S3n-tTW4", 257},
    {1, "libkernel.prx", "libkernel", "yu17wG8L5FI", 257},
    {1, "libkernel.prx", "libkernel", "188x57JYp0g", 257},
    {1, "libkernel.prx", "libkernel", "12wOHk8ywb0", 257},
    {1, "libkernel.prx", "libkernel", "Zxa0VhQVTsk", 257},
    {1, "libkernel.prx", "libkernel", "4czppHBiriw", 257},
    {1, "libkernel.prx", "libkernel", "R1Jvn8bSCW8", 257},
    {1, "libkernel.prx", "libkernel", "x1X76arYMxU", 257},
    {1, "libkernel.prx", "libkernel", "Ru36fiTtJzA", 257},
    {1, "libkernel.prx", "libkernel", "El+cQ20DynU", 257},
    {1, "libkernel.prx", "libkernel", "T72hz6ffq08", 257},
    {1, "libkernel.prx", "libkernel", "W0Hpm2X0uPE", 257},
    {1, "libkernel.prx", "libkernel", "1tKyG7RlMJo", 257},
    {1, "libkernel.prx", "libkernel", "9lvj5DjHZiA", 257},
    {1, "libSceSystemService.prx", "libSceSystemService", "mPpPxv5CZt4", 257},
    {1, "libkernel.prx", "libkernel", "9bfdLIyuwCY", 257},
    {1, "libSceRtc.prx", "libSceRtc", "zO9UL3qIINQ", 257},
    {1, "libSceSystemService.prx", "libSceSystemService", "8Lo6Zv94aho", 257},
    {1, "libSceSystemService.prx", "libSceSystemService", "3RQ5aQfnstU", 257},
    {1, "libSceSystemService.prx", "libSceSystemService", "Q3utJvma4Mo", 257},
    {1, "libkernel.prx", "libScePosix", "E6ao34wPw+U", 257},
    {1, "libkernel.prx", "libkernel", "Ou3iL1abvng", 257},
    {1, "libkernel.prx", "libkernel", "ejekcaNQNq0", 257},
    {1, "libkernel.prx", "libkernel", "BmMjYxmew1w", 257},
    {1, "libkernel.prx", "libkernel", "C+Khtbbx2g8", 257},
    {1, "libSceRandom.prx", "libSceRandom", "PI7jIZj4pcE", 257},
    {1, "libkernel.prx", "libSceCoredump", "Dbbkj6YHWdo", 257},
    {1, "libkernel.prx", "libSceCoredump", "Uxqkdta7wEg", 257},
    {2, "libc.prx", "libc", "CjQROLB88a4", 257},
    {2, "libc.prx", "libc", "QaTrhMKUT18", 257},
    {2, "libc.prx", "libc", "3m2ro+Di+Ck", 257},
    {2, "libc.prx", "libc", "Nmtr628eA3A", 257},
    {2, "libc.prx", "libc", "HNnWdT43ues", 257},
    {2, "libc.prx", "libc", "BKSCW2bCACA", 257},
    {2, "libc.prx", "libc", "RePA3bDBJqo", 257},
    {2, "libc.prx", "libc", "q0F6yS-rCms", 257},
    {2, "libc.prx", "libc", "YNzNkJzYqEg", 257},
    {2, "libc.prx", "libc", "5Xa2ACNECdo", 257},
    {2, "libc.prx", "libc", "NFLs+dRJGNg", 257},
    {2, "libc.prx", "libc", "xENtRue8dpI", 257},
    {2, "libc.prx", "libc", "Uq5K8tl8I9U", 257},
    {2, "libc.prx", "libc", "enqPGLfmVNU", 257},
    {2, "libc.prx", "libc", "5bBacGLyLOs", 257},
    {2, "libc.prx", "libc", "fiiNDnNBKVY", 257},
    {2, "libc.prx", "libc", "Av3zjWi64Kw", 257},
    {2, "libc.prx", "libc", "24m4Z4bUaoY", 257},
    {2, "libc.prx", "libc", "K+gcnFFJKVc", 257},
    {2, "libc.prx", "libc", "kDZvoVssCgQ", 257},
    {2, "libc.prx", "libc", "QxqK-IdpumU", 257},
    {2, "libc.prx", "libc", "zS94yyJRSUs", 257},
    {2, "libc.prx", "libc", "-9SIhUr4Iuo", 257},
    {2, "libc.prx", "libc", "stv1S3BKfgw", 257},
    {2, "libc.prx", "libc", "-VVn74ZyhEs", 257},
    {2, "libc.prx", "libc", "NU-T4QowTNA", 257},
    {2, "libc.prx", "libc", "3QIPIh-GDjw", 257},
    {2, "libc.prx", "libc", "0hlfW1O4Aa4", 257},
    {2, "libc.prx", "libc", "GlelR9EEeck", 257},
    {2, "libc.prx", "libc", "Y5DhuDKGlnQ", 257},
    {2, "libc.prx", "libc", "C6gWCWJKM+U", 257},
    {2, "libc.prx", "libc", "1t1-JoZ0sZQ", 257},
    {2, "libc.prx", "libc", "H+8UBOwfScI", 257},
    {2, "libc.prx", "libc", "EiMkgQsOfU0", 257},
    {3, "libSceNet.prx", "libSceNet", "beRjXBn-z+o", 257},
    {3, "libSceNet.prx", "libSceNet", "HQOwnfMGipQ", 257},
    {3, "libSceNet.prx", "libSceNet", "9wO9XrMsNhc", 257},
    {3, "libSceNet.prx", "libSceNet", "45ggEzakPJQ", 257},
    {3, "libSceNetCtl.prx", "libSceNetCtl", "iQw3iQPhvUQ", 257},
    {3, "libSceNetCtl.prx", "libSceNetCtl", "uBPlr0lbuiI", 257},
    {3, "libSceNetCtl.prx", "libSceNetCtl", "UJ+Z7Q+4ck0", 257},
    {3, "libSceNetCtl.prx", "libSceNetCtl", "0cBgduPRR+M", 257},
    {3, "libSceNetCtl.prx", "libSceNetCtl", "Rqm2OnZMCz0", 257},
    {3, "libSceNpAuth.prx", "libSceNpAuth", "H8wG9Bk-nPc", 257},
    {3, "libSceNpAuth.prx", "libSceNpAuth", "cE7wIsqXdZ8", 257},
    {3, "libSceNpAuth.prx", "libSceNpAuth", "RdsFVsgSpZY", 257},
    {3, "libSceNpTrophy2.prx", "libSceNpTrophy2", "EwNylPdWUTM", 257},
    {3, "libSceNpTrophy2.prx", "libSceNpTrophy2", "fYapWA9xVmA", 257},
    {3, "libSceNpUniversalDataSystem.prx", "libSceNpUniversalDataSystem", "jZCqWFgMehE", 257},
    {3, "libSceNpWebApi2.prx", "libSceNpWebApi2", "lQOCF84lvzw", 257},
    {3, "libSceNpWebApi2.prx", "libSceNpWebApi2", "OOY9+ObfKec", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "iLnckwH2WBQ", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "0YED2+p7aiI", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "5f9xDKxYjbY", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "XFQNeE+EwJU", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "BBoN-+1fjTA", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "veRySWMcttw", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "b+v7BB12y5I", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "+0jo0J7h4CM", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "13KoEaVmuJ8", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "wi2nosL6l1k", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "jxC6X62V4Yw", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "d-chdeX3Qmc", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "enuMll33T24", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "9OV-NYh2TAs", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "76U8Y1XJ5CE", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "yOUuI64kBuc", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "tnym874g8jE", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "RQfqM1BZuoc", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "5HZxpDKT1Xs", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "MRwiBFUbp1A", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "WU4eHoqbTKg", 257},
    {3, "libSceNpCppWebApi.prx", "libSceNpCppWebApi", "JFt2-LCxt4Y", 257},
    {3, "libSceJson2.prx", "libSceJson2", "Cxwy7wHq4J0", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut", "wVwPU50pS1c", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "4dq2rblWlg0", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "TViD1EZXkNI", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "G1YOKDJYX2Y", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "+k91hoTuoA8", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "erCWQR5eKiQ", 257},
    {4, "libSceAudioOut.prx", "libSceAudioOut2", "DImz2Ft9E2g", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "WkYtyOg30do", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "pA8xxaySl7A", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "HuViW4HnrOw", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "HXzjK9yI30k", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "eb-gvTYQcoY", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "MCJ8SkzsQxY", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "U46NwOiJpys", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "T0ynQY3mH-0", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "CBiu4mCE1DA", 257},
    {4, "libSceVideoOut.prx", "libSceVideoOut", "-Ozn0F1AFRg", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "o+NM86gEwFE", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "1ic5q-kdOsc", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "gMduXCLYrNg", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "0GAw7SmkwII", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "5z2gBlqxJ+0", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "m9JLPc3wOQw", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "Kyy1baXgaVU", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "ZLL31lzzxr4", 257},
    {4, "libScePsml_debug.prx", "libScePsml_mfsr2", "lrJwpLjKXRc", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "cQb8Zr8Q0Y0", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "j0+3uJMxYJY", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "jK+yuYCI7MA", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "EDq5bqCqYpA", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "pvUFDOHilnE", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "ZJCgt+aPHAU", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "d3lKWPM6odc", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "3A2X6OCHtnA", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "wkQR9+xTFKY", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "Q07J7XpvhrU", 257},
    {4, "libSceAmpr.prx", "libSceAmpr", "lwS-7y3jcBI", 257},
    {4, "libSceAgcDriver.prx", "libSceAgcDriver", "XlNp7jzGiPo", 257},
    {4, "libSceAgcDriver.prx", "libSceAgcDriver", "MM4IZSEYytQ", 257},
    {4, "libSceAgc.prx", "libSceAgc", "fd5Bp5tGTgo", 257},
    {5, "libScePlayGo.prx", "libScePlayGo", "73fF1MFU8hA", 256},
    {5, "libScePlayGo.prx", "libScePlayGo", "gUPGiOQ1tmQ", 256},
    {5, "libSceAppContent.prx", "libSceAppContent", "5bvvbUSiFs4", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "7gxh+5QubhY", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "ZiATpP9gEkA", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "VANhIWcqYak", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "3rHWaV-1KC4", 257},
    {5, "libSceUserService.prx", "libSceUserService", "rnEhHqG-4xo", 257},
    {5, "libSceUserService.prx", "libSceUserService", "ZKJtxdgvzwg", 257},
    {5, "libSceUserService.prx", "libSceUserService", "-3Y5GO+-i78", 257},
    {5, "libSceUserService.prx", "libSceUserService", "qWYHOFwqCxY", 257},
    {5, "libSceUserService.prx", "libSceUserService", "hD-H81EN9Vg", 257},
    {5, "libSceUserService.prx", "libSceUserService", "O6IW1-Dwm-w", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "Gl6w5i0JokY", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "SaKib2Ug0yI", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "2mfSRGdshtk", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "j8xKtiFj0SY", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "8EA5OMIL1lQ", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "oQySEUfgXRA", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "QwOO7vegnV8", 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", "cduy9v4YmT4", 257},
    {5, "libSceIme.prx", "libSceIme", "eaFXjfJv3xs", 257},
    {5, "libSceIme.prx", "libSceIme", "PMVehSlfZ94", 257},
    {5, "libSceIme.prx", "libSceIme", "-4GCfYdNF1s", 257},
    {5, "libScePad.prx", "libScePad", "fCWdlnmB1Ks", 257},
    {5, "libScePad.prx", "libScePad", "znaWI0gpuo8", 257},
    {5, "libSceAppContent.prx", "libSceAppContent", "99b82IKXpH4", 257},
    {5, "libSceUserService.prx", "libSceUserService", "woNpu+45RLk", 257},
    {5, "libSceSigninDialog.prx", "libSceSigninDialog", "Bw31liTFT3A", 257},
    {5, "libSceSigninDialog.prx", "libSceSigninDialog", "mlYGfmqE3fQ", 257},
    {5, "libSceSigninDialog.prx", "libSceSigninDialog", "LXlmS6PvJdU", 257},
    {5, "libSceSigninDialog.prx", "libSceSigninDialog", "JlpJVoRWv7U", 257},
    {5, "libSceContentExport.prx", "libSceContentExport", "0GnN4QCgIfs", 257},
    {5, "libSceContentExport.prx", "libSceContentExport", "+KDWny9Y-6k", 257},
    {5, "libSceContentSearch.prx", "libSceContentSearch", "dPj4ZtRcIWk", 256},
    {5, "libSceContentSearch.prx", "libSceContentSearch", "1xSZodB2geA", 256},
    {5, "libSceContentDelete.prx", "libSceContentDelete", "zoxb0wEChEM", 257},
    {5, "libSceContentDelete.prx", "libSceContentDelete", "5XLSih32qHA", 257},
    {6, "libSceVoice.prx", "libSceVoice", "b7kJI+nx2hg", 257},
    {6, "libSceVoice.prx", "libSceVoice", "54phPH2LZls", 257},
    {6, "libSceFont-module.prx", "libSceFont", "6DFUkCwQLa8", 257},
    {6, "libSceFont-module.prx", "libSceFont", "vzHs3C8lWJk", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "TFyU+KFBv54", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "y7JD1gfwyfA", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "xddD23+8TfQ", 257},
    {6, "libSceVoice.prx", "libSceVoice", "cJLufzou6bc", 257},
    {6, "libSceShare.prx", "libSceShare", "Sygnk9dr5WQ", 257},
    {6, "libSceShare.prx", "libSceShare", "KnsfHKmZqFA", 257},
    {6, "libSceShare.prx", "libSceShare", "ErH6tKS7fzE", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "jO8DM8oyego", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "JT+t00a3TxA", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "eQH7nWPcAgc", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "eiqMCt9UshI", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "+4DegjBqV1g", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "uqcPJLWL08M", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "+yqjab2fUJA", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "-Rjp3-YViXc", 257},
    {6, "libSceSharePlay.prx", "libSceSharePlay", "isruqthpYcw", 257},
    {6, "libSceSharePlay.prx", "libSceSharePlay", "UaLjloJinow", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "hw5KNqAAels", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "OzKvTvg3ZYU", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "IQtb-TaIjSM", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "eOxGbG3sPb0", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "69u+XqsoNd0", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "HFcQl9TMcFQ", 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", "Z0eQj8m7XA8", 257},
    {6, "libSceNpManager.prx", "libSceNpManager", "M3wFXbYQtAA", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "UOjiprYwVNw", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "SoWHuVW0gpU", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "2jiIxUmcsGo", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "X0HZNbSiqyg", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "t4e879M-cSw", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "8ntsRd07EQA", 257},
    {6, "libSceTextToSpeech2.prx", "libSceTextToSpeech2", "08JSg9p6bgQ", 257},
    {4, "libSceAgc.prx", "libSceAgc", services::Batch4::fusion_postfix, 257},
    {5, "libSceAppContent.prx", "libSceAppContent", services::Batch5::format_nid, 257},
    {5, "libSceSaveData.native.prx", "libSceSaveData_native", services::Batch5::sync_nid, 257},
    {5, "libSceIme.prx", "libSceIme", services::scoped_keyboard_nids[0], 257},
    {5, "libSceIme.prx", "libSceIme", services::scoped_keyboard_nids[1], 257},
    {5, "libSceRemoteplay.prx", "libSceRemoteplay", services::scoped_remoteplay_nids[0], 257},
    {5, "libSceRemoteplay.prx", "libSceRemoteplay", services::scoped_remoteplay_nids[1], 257},
    {5, "libSceRemoteplay.prx", "libSceRemoteplay", services::scoped_remoteplay_nids[2], 257},
    {5, "libSceSigninDialog.prx", "libSceSigninDialog", services::Batch5::signin_result_nid, 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[0], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[1], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[2], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[3], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[4], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[5], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[6], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[7], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[8], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[9], 257},
    {6, "libSceNpEntitlementAccess.prx", "libSceNpEntitlementAccess", services::scoped_entitlement_nids[10], 257},
    {6, "libSceNpUtility.prx", "libSceNpUtility", services::scoped_bandwidth_nids[0], 257},
    {6, "libSceNpUtility.prx", "libSceNpUtility", services::scoped_bandwidth_nids[1], 257},
    {6, "libSceNpUtility.prx", "libSceNpUtility", services::scoped_bandwidth_nids[2], 257},
    {6, "libSceNpUtility.prx", "libSceNpUtility", services::scoped_bandwidth_nids[3], 257},
};
// Reserve the tail of the RX trampoline page. The catalog checks the
// end of its 16-byte callback slots before installing any of these pairs.
inline constexpr auto batch_first = traps + 3 * page + 0xc00;
inline constexpr auto batch_end = batch_first + 2 * std::size(batch_imports);
static_assert(batch_end <= extended_first);

struct ScopedBatches {
    std::tuple<services::Batch1, services::Batch2, services::Batch3,
               services::Batch4, services::Batch5, services::Batch6> handlers;
    template<class A> void checkpoint(A& ar) {
        std::apply([&](auto&... h) { (h.checkpoint(ar), ...); }, handlers);
    }
    template<class F> static decltype(auto) visit(unsigned group, F f) {
        switch (group) {
        case 1: return f(std::integral_constant<size_t, 0>{});
        case 2: return f(std::integral_constant<size_t, 1>{});
        case 3: return f(std::integral_constant<size_t, 2>{});
        case 4: return f(std::integral_constant<size_t, 3>{});
        case 5: return f(std::integral_constant<size_t, 4>{});
        case 6: return f(std::integral_constant<size_t, 5>{});
        default: throw std::runtime_error("unknown_service_batch");
        }
    }
    static void offer(loader::LinkOptions& options) {
        options.native_dependencies.push_back({"libkernel.prx", "libkernel", "libSceCoredump",
                0x101, 1, 0x209, loader::NativeStartup::stateless, {}});
        for (auto& dep : options.native_dependencies) {
            if (dep.abi != 0x209 || dep.library_bits != 1) continue;
            if (dep.library == "libSceAppContent" && dep.module != "libSceAppContentUtil") continue;
            if ((dep.library == "libSceIme" || dep.library == "libSceSaveData_native" ||
                 dep.library == "libSceNpUtility" || dep.library == "libSceNpEntitlementAccess" ||
                 dep.library == "libSceRemoteplay" || dep.library == "libSceSigninDialog") && dep.module != dep.library) continue;
            for (const auto& item : batch_imports) {
                if (dep.dependency != item.module || dep.library != item.library ||
                    dep.module_bits != item.module_version ||
                    std::ranges::any_of(dep.exports, [&](auto& e) { return e.nid == item.nid; })) continue;
                if (!visit(item.group, [&](auto i) {
                    using Handler = std::tuple_element_t<i, decltype(handlers)>;
                    return Handler::accepts(item.module, item.library, item.nid);
                })) continue;
                if (dep.startup == loader::NativeStartup::offline_lazy)
                    dep.startup = loader::NativeStartup::stateless;
                if (dep.startup != loader::NativeStartup::stateless) continue;
                dep.exports.push_back({std::string(item.nid), loader::SymbolKind::function,
                                       batch_first + 2 * size_t(&item - batch_imports)});
            }
        }
    }
    template<class Result = uint64_t, class Context> Result dispatch(uint64_t pc, std::string_view module, std::string_view nid,
                      cpu::Registers r, Context&& context) {
        if (pc < batch_first || pc >= batch_end || (pc & 1))
            throw std::runtime_error("invalid_batch_slot");
        const auto& item = batch_imports[(pc - batch_first) / 2];
        if (module != item.module || nid != item.nid) throw std::runtime_error("invalid_batch_binding");
        return visit(item.group, [&](auto i) -> Result {
            return context(std::get<i>(handlers), r);
        });
    }
};
}
