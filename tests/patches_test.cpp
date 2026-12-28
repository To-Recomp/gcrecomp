// SPDX-License-Identifier: MIT
//
// Run-time game patches: the list comes from GCRECOMP_PATCHES when it is set (even empty), else from the game's default, and a
// name has to be a whole entry of it.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gcrecomp/runtime.h"

#ifdef _WIN32
// The CRT has no setenv/unsetenv; an empty value removes the variable there.
static void set_env(const char* name, const char* value) { _putenv_s(name, value); }
static void unset_env(const char* name) { _putenv_s(name, ""); }
#else
static void set_env(const char* name, const char* value) { setenv(name, value, 1); }
static void unset_env(const char* name) { unsetenv(name); }
#endif

using namespace gcrecomp;

static int g_failures = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

int main() {
    CHECK(patch_listed("a,b", "a"));
    CHECK(patch_listed("a,b", "b"));
    CHECK(!patch_listed("a,b", "c"));
    CHECK(!patch_listed("ab,c", "a"));      // a whole entry, not a prefix
    CHECK(!patch_listed("ab,c", "b"));
    CHECK(!patch_listed("", "a"));
    CHECK(!patch_listed(nullptr, "a"));
    CHECK(patch_listed("x,,a", "a"));       // empty entries are harmless

    unset_env("GCRECOMP_PATCHES");
    CHECK(patches_list().empty());          // nothing is on unless asked for
    patches_default("uncap_field_fps");
    CHECK(patches_list() == "uncap_field_fps");
    set_env("GCRECOMP_PATCHES", "other");
    CHECK(patches_list() == "other");       // the variable replaces the game's default
#ifndef _WIN32   // an empty variable cannot exist in the Windows CRT
    set_env("GCRECOMP_PATCHES", "");
    CHECK(patches_list().empty());          // an empty variable turns the default off
#endif
    unset_env("GCRECOMP_PATCHES");
    CHECK(patch_enabled("uncap_field_fps"));   // first use: the default list
    CHECK(!patch_enabled("not_listed"));

    if (g_failures) return 1;
    std::printf("patches: ok\n");
    return 0;
}
