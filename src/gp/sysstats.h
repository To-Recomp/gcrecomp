// SPDX-License-Identifier: MIT
//
// What the process costs the machine, for the overlay's detailed statistics: the processor time the process and its busiest thread took since the last sample, the
// load of the whole machine, and the memory the process holds. Linux reads /proc; Windows asks for the process and system times (no thread detail there).
#pragma once

#include <cstdint>
#include <string>

namespace gcrecomp::gp::sysstats {

struct Usage {
    bool valid = false;       // false until two samples exist (a load is a difference)
    int cores = 1;            // logical processors of the machine
    double process = 0.0;     // processor time of the process as a fraction of one core (2.0 = two cores busy)
    double machine = -1.0;    // load of the whole machine, 0..1; negative = unknown
    double busiest = -1.0;    // processor time of the busiest thread as a fraction of one core; negative = unknown
    std::string busiest_name;
    uint64_t rss_bytes = 0;   // memory the process holds in RAM; 0 = unknown
};

// The usage since the previous call (the first call only records the starting point). Cheap enough for four calls a second.
Usage sample();

// Linux: the fields of one /proc/<pid>/stat or /proc/<pid>/task/<tid>/stat line that matter here. The command name sits in brackets and may hold spaces and
// brackets, so the line is read from its last ')'. False when the line is not that.
bool parse_stat_line(const std::string& line, std::string& comm, uint64_t& utime_ticks, uint64_t& stime_ticks);
// The first line of /proc/stat ("cpu  user nice system idle iowait irq softirq steal ..."): the ticks all the processors spent, and those spent idle (idle + iowait).
bool parse_cpu_line(const std::string& line, uint64_t& total_ticks, uint64_t& idle_ticks);

}  // namespace gcrecomp::gp::sysstats
