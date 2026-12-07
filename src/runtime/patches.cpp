// SPDX-License-Identifier: MIT
//
// Game patches that are switched at run time (RelBranchPatch in rel_recomp.h): GCRECOMP_PATCHES=name[,name...].
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>

#include "gcrecomp/runtime.h"

namespace gcrecomp {

bool patch_enabled(const char* name) {
    static const std::set<std::string> enabled = [] {
        std::set<std::string> names;
        const char* list = std::getenv("GCRECOMP_PATCHES");
        while (list && *list) {
            const char* end = list;
            while (*end && *end != ',') ++end;
            if (end > list) names.emplace(list, end);
            list = *end ? end + 1 : end;
        }
        return names;
    }();
    if (enabled.find(name) == enabled.end()) return false;
    static std::mutex mu;
    static std::set<std::string> announced;
    std::lock_guard<std::mutex> lk(mu);
    if (announced.insert(name).second) std::fprintf(stderr, "[patch] %s\n", name);
    return true;
}

}  // namespace gcrecomp
