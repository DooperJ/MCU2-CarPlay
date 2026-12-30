#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace carplay {

// Runs a shell command and returns what it printed, cut off after `max`. The command has to limit its
// own run time (`timeout 3 ...`). Never pass on text that a phone or the network chose.
std::string run_output(const std::string& command, size_t max = 16384);

// Starts a program that goes on without us: a session of its own, none of our open files, its output added
// to `log`. args[0] is a full path. False only if it could not be started at all.
bool run_detached(const std::vector<std::string>& args, const std::string& log);

} // namespace carplay
