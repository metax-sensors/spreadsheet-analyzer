#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>

#include "dicts.hpp"

[[nodiscard]] auto isHDF5File(const std::filesystem::path& path) -> bool;

// Every group holding an integer `time` dataset (epoch in s/ms/us/ns) contributes
// its other 1-D numeric datasets of the same length as series "<group>/<dataset>".
auto loadHDF5(const std::filesystem::path& path) -> std::unordered_map<std::string, immediate_dict>;
