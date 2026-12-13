// SPDX-License-Identifier: MIT
// The recording command: what is in it, and that a path with spaces or quotes stays one argument.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ffmpeg_cmd.h"

using namespace gcrecomp::gp::features;

static int g_failures = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

int main() {
    CHECK(quote("a b", false) == "'a b'");
    CHECK(quote("it's", false) == "'it'\\''s'");
    CHECK(quote("C:\\Program Files\\ffmpeg.exe", true) == "\"C:\\Program Files\\ffmpeg.exe\"");
    CHECK(quote("say \"hi\"", true) == "\"say \\\"hi\\\"\"");

    const std::string cmd = ffmpeg_command("ffmpeg", 1280, 960, 23, "/tmp/out.mp4", "libx264", false);
    CHECK(cmd.rfind("'ffmpeg' ", 0) == 0);
    CHECK(cmd.find("-video_size 1280x960") != std::string::npos && cmd.find("-crf 23 ") != std::string::npos);
    CHECK(cmd.find("-pixel_format rgb24") != std::string::npos && cmd.find("-i - ") != std::string::npos);
    CHECK(cmd.size() > 15 && cmd.compare(cmd.size() - 15, 15, " '/tmp/out.mp4'") == 0);

    CHECK(cmd.find("-c:v libx264 -preset veryfast -crf 23") != std::string::npos);
    CHECK(ffmpeg_command("f", 640, 480, 18, "o", "libopenh264", false).find("-c:v libopenh264 -b:v 12M") != std::string::npos);
    CHECK(ffmpeg_command("f", 640, 480, 28, "o", "libopenh264", false).find("-b:v 3M") != std::string::npos);
    CHECK(ffmpeg_command("f", 640, 480, 18, "o", "mpeg4", false).find("-q:v 2 ") != std::string::npos);
    CHECK(ffmpeg_command("f", 640, 480, 51, "o", "mpeg4", false).find("-q:v 21 ") != std::string::npos);

    // The encoder comes from `ffmpeg -encoders`: x264 first, then OpenH264, then mpeg4; hardware and AV1 ones are not ours to pick.
    const std::string listing =
        "Encoders:\n V..... = Video\n ------\n V....D libaom-av1           libaom AV1\n V....D h264_nvenc           NVIDIA NVENC\n"
        " V....D libopenh264          OpenH264 H.264\n V..... mpeg4               MPEG-4 part 2\n A....D aac                 AAC\n";
    CHECK(choose_encoder(listing) == "libopenh264");
    CHECK(choose_encoder(listing + " V....D libx264             libx264 H.264\n") == "libx264");
    CHECK(choose_encoder(" V..... mpeg4  x\n") == "mpeg4");
    CHECK(choose_encoder(" V....D h264_nvenc  x\n A....D libx264  not a video one\n").empty());
    CHECK(choose_encoder("").empty());

#ifndef _WIN32
    // The shell must see the program and the output as one argument each, whatever they hold.
    const std::string program = "/tmp/it's a dir/ffmpeg", output = "/tmp/my \"video\" $HOME.mp4";
    const std::string echo = "printf '%s\\n' " + quote(program, false) + " " + quote(output, false);
    FILE* p = popen(echo.c_str(), "r");
    char line[512];
    std::string got;
    while (p && std::fgets(line, sizeof line, p)) got += line;
    if (p) pclose(p);
    CHECK(got == program + "\n" + output + "\n");
#endif
    if (g_failures) return 1;
    std::printf("ffmpeg_cmd_test: all passed\n");
    return 0;
}
