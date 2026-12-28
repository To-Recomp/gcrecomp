// SPDX-License-Identifier: MIT
#include "ffmpeg_cmd.h"

#include <algorithm>

namespace gcrecomp::gp::features {

std::string quote(const std::string& s, bool windows) {
    if (windows) {
        std::string out = "\"";
        for (const char c : s) out += c == '"' ? "\\\"" : std::string(1, c);
        return out + "\"";
    }
    std::string out = "'";
    for (const char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string choose_encoder(const std::string& listing) {
    for (const char* want : {"libx264", "libopenh264", "mpeg4"}) {
        size_t from = 0;
        while (from < listing.size()) {
            size_t to = listing.find('\n', from);
            if (to == std::string::npos) to = listing.size();
            const std::string line = listing.substr(from, to - from);
            from = to + 1;
            // " V....D libx264   libx264 H.264 ...": the flags (video first), then the name.
            if (line.size() < 8 || line[1] != 'V') continue;
            const size_t start = line.find_first_not_of(' ', line.find(' ', 1));
            if (start == std::string::npos) continue;
            const size_t end = line.find(' ', start);
            if (line.substr(start, end == std::string::npos ? std::string::npos : end - start) == want) return want;
        }
    }
    return "";
}

std::string ffmpeg_command(const std::string& ffmpeg, int width, int height, int crf, const std::string& output, const std::string& encoder, bool windows) {
    std::string codec;
    if (encoder == "libx264") codec = "-c:v libx264 -preset veryfast -crf " + std::to_string(crf);
    else if (encoder == "libopenh264") codec = "-c:v libopenh264 -b:v " + std::string(crf <= 18 ? "12M" : crf <= 23 ? "6M" : "3M");
    else if (encoder == "mpeg4") codec = "-c:v mpeg4 -q:v " + std::to_string(std::min(31, std::max(2, 2 + (crf - 18) * 6 / 10)));
    else codec = "-c:v " + encoder;
    return quote(ffmpeg, windows) + " -hide_banner -loglevel error -y -f rawvideo -pixel_format rgb24 -video_size " + std::to_string(width) + "x" +
           std::to_string(height) + " -use_wallclock_as_timestamps 1 -i - -vf \"scale=trunc(iw/2)*2:trunc(ih/2)*2,format=yuv420p\" -r 60 " + codec + " " +
           quote(output, windows);
}

}  // namespace gcrecomp::gp::features
