// Crash simulation: record every device write of a workload, then mount what could be left.
#pragma once
#include "spec.hpp"

namespace strata {

struct CrashOptions {
  Layout layout;
  int devices = 1;
  u32 blocks = 512;
  Bug bug = Bug::kNone;
  u64 seed = 1;
  int max_bits = 8;      // epochs with at most this many in-flight blocks are enumerated fully
  int random_states = 24; // extra random subsets for larger epochs
  bool tears = true;     // also tear and bit-flip in-flight blocks
  int nested_every = 40; // crash again during one recovery in this many
  u64 stop_after = 1;    // failures to collect before giving up
};
struct CrashReport {
  u64 epochs = 0, exhaustive = 0, states = 0, torn = 0, nested = 0, blocks_in_flight = 0;
  std::vector<std::string> failures;
  void add(const CrashReport& o);
};

// Runs the commands against a recorded pool and checks every simulated crash: the image must
// mount, its state must equal the specification after some prefix of the commands that covers
// everything made durable, and fsck with full verification must be clean.
CrashReport crash_test(const std::vector<std::string>& commands, const CrashOptions& o);
std::vector<std::string> random_workload(u64 seed, size_t commands);
// Shortest failing subsequence found by delta debugging.
std::vector<std::string> minimise_crash(std::vector<std::string> commands, const CrashOptions& o);

}  // namespace strata
