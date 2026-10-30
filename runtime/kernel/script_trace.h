#pragma once
// UnrealScript call tracer (script_trace.cpp): control commands scriptcount, scriptstop, scriptlog.
#include <cstdint>
#include <string>

namespace lc::script {

void startCounting();
void stopCounting(const std::string& path);
void logNext(int count);
// Line-check logging inside a watched script function (LOLLIPOP_SCRIPT_LINECHECK).
bool watchesLineChecks();
bool isWatchedFunction(uint32_t function);
int& watchDepth();
void logLineCheck(uint32_t hit, uint32_t source, uint32_t end, uint32_t start, uint32_t flags, uint32_t extent,
                  uint32_t result);

}  // namespace lc::script
