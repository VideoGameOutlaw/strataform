// Pieces of the command-line tool.
#pragma once
#include <functional>
#include <string>

#include "spec.hpp"

namespace strata {
struct Target {
  Bytes ds, path;
};
using HostReader = std::function<void(const std::string&, const std::function<void(std::string_view)>&)>;
int list_command(Volume& v, const Target& t);
int cat_command(Volume& v, const Target& t);
void copy_in(Volume& v, const std::string& host, const Target& t, const HostReader& read);
void copy_out(Volume& v, const Target& t, const std::string& host);
int shell_command(Volume& v);
int oracle_command(u32 record);
int trace_command();
}  // namespace strata
