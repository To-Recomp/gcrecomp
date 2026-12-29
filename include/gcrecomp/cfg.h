#pragma once
// =============================================================================
// gcrecomp — Control Flow Graph
//
// Analyzes disassembled PPC code to identify functions, basic blocks,
// and call targets. Used by the PPC-to-C code generator.
// =============================================================================

#include "gcrecomp/ppc.h"
#include "gcrecomp/dol.h"
#include <cstdint>
#include <string>
#include <vector>
#include <set>
#include <map>

namespace gcrecomp {

struct BasicBlock {
    uint32_t start;
    uint32_t end;
    std::vector<uint32_t> successors;
    std::vector<uint32_t> predecessors;
    std::vector<PPCInsn>  instructions;
    std::vector<uint32_t> jump_table_targets; // Resolved targets from bctr switch tables
    bool     is_entry;
    bool     is_return;
};

struct Function {
    uint32_t entry;
    std::string name;
    std::vector<uint32_t> block_addrs;
    std::map<uint32_t, BasicBlock> blocks;
    std::set<uint32_t> calls;
    bool     is_leaf;
};

// Heuristic: does `addr` begin a function (frame set up, or a leaf that never touches r1), as
// opposed to landing mid-function in somebody's epilogue? See cfg_builder.cpp.
bool looks_like_function_entry(uint32_t addr, const DOLFile& dol);

struct CFG {
    std::map<uint32_t, Function> functions;
    std::set<uint32_t> call_targets;
    // An unconditional `b` to the entry of another function is a tail call: it is not laid out as a block of the
    // jumping function, and the emitter calls the target (so a native replacement of the target, OSWakeupThread for
    // one, is reached instead of a copy of its body).
    bool split_tail_calls = false;

    void build(const DOLFile& dol);
    void scan_targets(const DOLFile& dol);
    void add_extra_entries(const std::vector<uint32_t>& addrs);
    void build_functions(const DOLFile& dol);
    void discover_functions(const DOLFile& dol);
    // Seed `entry` and build its Function now (used after build_functions(), e.g. by pointer discovery).
    void add_function(uint32_t entry, const DOLFile& dol);
    void build_blocks(Function& func, const DOLFile& dol);
    std::vector<uint32_t> detect_jump_table(const Function& func, uint32_t bctr_addr, const DOLFile& dol);
    void print_stats() const;
};

} // namespace gcrecomp
