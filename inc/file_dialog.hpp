#pragma once

#include <filesystem>
#include <vector>

auto selectFilesFromDialog(bool select_folder, bool csv_only = false) -> std::vector<std::filesystem::path>;
