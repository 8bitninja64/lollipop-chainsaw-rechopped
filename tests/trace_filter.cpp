#include "kernel/trace_filter.h"

static_assert(lc::traceFilterMatches("hostprof,frametime,cpstats,framegap,hosttime", "cpstats"));
static_assert(!lc::traceFilterMatches("hostprof,frametime,cpstats,framegap,hosttime", "cp"));
static_assert(!lc::traceFilterMatches("predstats", "pred"));
static_assert(!lc::traceFilterMatches("texture", "tex"));
static_assert(lc::traceFilterMatches(" cp ; hostprof\tframetime\n", "hostprof"));
static_assert(lc::traceFilterMatches("cp", "cp"));
static_assert(!lc::traceFilterMatches("", "cp"));
static_assert(!lc::traceFilterMatches("all", ""));
static_assert(lc::traceFilterMatches("all", "hostprof"));
static_assert(!lc::traceFilterMatches("small", "cp"));
int main() {}
