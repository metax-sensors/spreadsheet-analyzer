#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>

#include "dicts.hpp"

[[nodiscard]] auto isHDF5File(const std::filesystem::path& path) -> bool;

// Every group holding a numeric `time` dataset contributes
// its other 1-D numeric datasets of the same length as series "<group>/<dataset>".
// `time` uses its CF-style `units` attribute ("ns since 1970-01-01"), else s/ms/us/ns
// guessed by magnitude. Series units: `units` attribute, else "(unit)" in the name.
auto loadHDF5(const std::filesystem::path& path) -> std::unordered_map<std::string, immediate_dict>;
