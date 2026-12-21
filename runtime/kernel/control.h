#pragma once
// Live control of a running game for automated testing.
// LOLLIPOP_CONTROL=<file>: lines appended to the file are executed in order:
//   press <buttons> [ms]   tap buttons ('+'-separated names incl. lt/rt, default 150 ms)
//   hold <buttons>         keep buttons down until release
//   release                let go of everything (buttons and sticks)
//   stick <lx> <ly> [<rx> <ry>]   stick positions in -1..1
//   wait <ms>              delay the following commands
//   shot <file.bmp>        save the next presented frame
//   burst <count> <dir>    save the next count frames as dir/burst_NNNNN.bmp
//   traceframe             log every draw of the next frame (like LOLLIPOP_TRACE_FRAME)
//   prepareshaders         start shader preparation in the background (F1 > Graphics button)
//   dumpframe              save the next frame's resolved textures to build/resolved
//   profile                start the host profiler window (LOLLIPOP_TRACE=hostprof)
//   peek [*]addr[+off] [n] log n guest words at addr ('*': through the pointer at addr)
//                          (or a pointer chain addr>off>off: each '>' loads, then adds off)
//   poke <addr> <hex>...   write guest words at a peek-style address (testing aid)
//   list <head> <next> [n] walk a linked list from *head (next pointer at +next), n words each
//   findf <f> [<f>...]     log guest addresses holding these consecutive floats
//   countstart / countstop <file>  count guest function entries in between, write them (builds
//                          configured with -DLOLLIPOP_ENTRY_COUNTS=ON)
//   watchw <addr>          hardware watchpoint: log the guest code writing those 4 bytes
//   clock                  log host milliseconds (timing measurements)
//   threads                log every guest thread: recent functions and backtrace
//   scriptcount / scriptstop <file>   count UnrealScript calls in between (script_trace.cpp)
//   scriptlog <n>          log the next n UnrealScript calls
//   dump <addr> <size> <file>   write raw guest memory (hex address and size) to a file
//   quit                   exit the process
#include <cstdint>
#include <string>

namespace lc::control {

struct PadState {
    uint16_t buttons = 0;
    uint8_t leftTrigger = 0, rightTrigger = 0;
    int16_t thumbs[4] = {};  // LX, LY, RX, RY
};

// True when LOLLIPOP_CONTROL is set; the pad state then replaces controller 0.
bool active();
// Diagnostic commands remain active after handing input back to the player.
bool overridesPad();
PadState pad();
// Returns the path of a pending screenshot request and clears it.
std::string takeScreenshotRequest();
// True once after a command of that name (traceframe, dumpframe).
bool takeFlag(const std::string& name);
// Pixel shader selected by captureps <hex>; zero means no pending request.
uint64_t takeCaptureShader();
bool takeOmittedShader(uint64_t& shader);

}  // namespace lc::control
