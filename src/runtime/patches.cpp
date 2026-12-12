// SPDX-License-Identifier: MIT
//
// Game patches that are switched at run time (RelBranchPatch in rel_recomp.h): GCRECOMP_PATCHES=name[,name...], or the
// list a game gives with patches_default() when the variable is not set.
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>

#include "gcrecomp/runtime.h"

namespace gcrecomp {

namespace {
std::string g_default;   // set by patches_default() before the first patch_enabled()
}

void patches_default(const char* list) { g_default = list ? list : ""; }

bool patch_listed(const char* list, const char* name) {
    const std::string wanted = name;
    while (list && *list) {
        const char* end = list;
        while (*end && *end != ',') ++end;
        if (std::string(list, end) == wanted) return true;
        list = *end ? end + 1 : end;
    }
    return false;
}

std::string patches_list() {
    const char* env = std::getenv("GCRECOMP_PATCHES");
    return env ? env : g_default;   // a variable that is set (even empty) replaces the game's default list
}

bool patch_enabled(const char* name) {
    static const std::string list = patches_list();
    if (!patch_listed(list.c_str(), name)) return false;
    static std::mutex mu;
    static std::set<std::string> announced;
    std::lock_guard<std::mutex> lk(mu);
    if (announced.insert(name).second) std::fprintf(stderr, "[patch] %s\n", name);
    return true;
}

}  // namespace gcrecomp
