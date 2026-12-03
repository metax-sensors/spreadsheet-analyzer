#include "hdf5_handling.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "date/date.h"
#include "hdf5.h"
#include "spdlog/spdlog.h"
#include "string_helpers.hpp"

namespace {
	struct h5_handle {
		hid_t id;
		herr_t (*close)(hid_t);
		~h5_handle() {
			if (id >= 0) {
				close(id);
			}
		}
	};

	// Readable as a 1-D vector<T>? Returns empty if not.
	template <typename T>
	auto readVector(hid_t file, const std::string& name, hid_t mem_type) -> std::vector<T> {
		const h5_handle ds{H5Dopen2(file, name.c_str(), H5P_DEFAULT), H5Dclose};
		if (ds.id < 0) {
			return {};
		}

		const h5_handle type{H5Dget_type(ds.id), H5Tclose};
		const auto cls = H5Tget_class(type.id);
		if (cls != H5T_INTEGER && cls != H5T_FLOAT) {
			return {};
		}

		const h5_handle space{H5Dget_space(ds.id), H5Sclose};
		if (H5Sget_simple_extent_ndims(space.id) != 1) {
			return {};
		}

		hsize_t n{};
		H5Sget_simple_extent_dims(space.id, &n, nullptr);
		std::vector<T> out(n);
		if (n > 0 && H5Dread(ds.id, mem_type, H5S_ALL, H5S_ALL, H5P_DEFAULT, out.data()) < 0) {
			return {};
		}
		return out;
	}

	// String attribute of the object at `path` (fixed or variable length), empty if absent.
	auto readStringAttribute(hid_t file, const std::string& path, const char* attr_name) -> std::string {
		const auto obj_path = path.empty() ? std::string{"/"} : path;
		if (H5Aexists_by_name(file, obj_path.c_str(), attr_name, H5P_DEFAULT) <= 0) {
			return {};
		}

		const h5_handle attr{H5Aopen_by_name(file, obj_path.c_str(), attr_name, H5P_DEFAULT, H5P_DEFAULT), H5Aclose};
		const h5_handle type{H5Aget_type(attr.id), H5Tclose};
		const h5_handle space{H5Aget_space(attr.id), H5Sclose};
		if (H5Tget_class(type.id) != H5T_STRING || H5Sget_simple_extent_npoints(space.id) != 1) {
			return {};
		}

		const h5_handle mem_type{H5Tget_native_type(type.id, H5T_DIR_ASCEND), H5Tclose};
		std::string out{};
		if (H5Tis_variable_str(type.id) > 0) {
			char* buf = nullptr;
			if (H5Aread(attr.id, mem_type.id, &buf) >= 0 && buf != nullptr) {
				out = buf;
				H5free_memory(buf);
			}
		} else {
			std::string buf(H5Tget_size(type.id), '\0');
			if (H5Aread(attr.id, mem_type.id, buf.data()) >= 0) {
				out = buf.c_str();  // fixed-length strings may be null- or space-padded
				while (!out.empty() && out.back() == ' ') {
					out.pop_back();
				}
			}
		}
		return out;
	}

	struct time_scale_t {
		double seconds_per_tick;
		time_t epoch;
	};

	// CF-style time units: "<unit> [since <date>]", e.g. "nanoseconds since 1970-01-01T00:00:00Z".
	auto parseTimeUnits(std::string_view units) -> std::optional<time_scale_t> {
		units = trim(units);
		const auto since = units.find(" since ");
		auto unit = std::string{trim(units.substr(0, since))};
		std::ranges::transform(unit, unit.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

		static const std::map<std::string, double, std::less<>> scales{
			{"ns", 1e-9}, {"nanosecond", 1e-9}, {"nanoseconds", 1e-9},
			{"us", 1e-6}, {"microsecond", 1e-6}, {"microseconds", 1e-6},
			{"ms", 1e-3}, {"millisecond", 1e-3}, {"milliseconds", 1e-3},
			{"s", 1.0}, {"sec", 1.0}, {"second", 1.0}, {"seconds", 1.0},
			{"min", 60.0}, {"minute", 60.0}, {"minutes", 60.0},
			{"h", 3600.0}, {"hour", 3600.0}, {"hours", 3600.0},
			{"d", 86400.0}, {"day", 86400.0}, {"days", 86400.0},
		};
		const auto scale = scales.find(unit);
		if (scale == scales.end()) {
			return std::nullopt;
		}
		if (since == std::string_view::npos) {
			return time_scale_t{.seconds_per_tick = scale->second, .epoch = 0};
		}

		auto epoch_str = std::string{trim(units.substr(since + 7))};
		if (epoch_str.ends_with('Z')) {
			epoch_str.pop_back();
		}
		for (const auto* fmt : {"%Y-%m-%dT%H:%M:%S%Ez", "%Y-%m-%d %H:%M:%S%Ez", "%Y-%m-%dT%H:%M:%S", "%Y-%m-%d %H:%M:%S",
		                        "%Y-%m-%d"}) {
			std::istringstream ss{epoch_str};
			std::chrono::sys_seconds tp{};
			ss >> date::parse(fmt, tp);
			if (!ss.fail() && (ss >> std::ws).eof()) {
				return time_scale_t{.seconds_per_tick = scale->second, .epoch = std::chrono::system_clock::to_time_t(tp)};
			}
		}
		return std::nullopt;
	}

	// Epoch timestamps of unknown resolution -> seconds, judged by magnitude.
	auto guessTimeScale(double t) -> time_scale_t {
		const auto a = t < 0 ? -t : t;
		if (a > 1e17) return {.seconds_per_tick = 1e-9, .epoch = 0};
		if (a > 1e14) return {.seconds_per_tick = 1e-6, .epoch = 0};
		if (a > 1e11) return {.seconds_per_tick = 1e-3, .epoch = 0};
		return {.seconds_per_tick = 1.0, .epoch = 0};
	}
}  // namespace

auto isHDF5File(const std::filesystem::path& path) -> bool {
	auto ext = path.extension().string();
	std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return ext == ".h5" || ext == ".hdf5" || ext == ".he5";
}

auto loadHDF5(const std::filesystem::path& path) -> std::unordered_map<std::string, immediate_dict> {
	H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);  // we report failures ourselves

	const auto u8 = path.u8string();
	const h5_handle file{H5Fopen(reinterpret_cast<const char*>(u8.c_str()), H5F_ACC_RDONLY, H5P_DEFAULT), H5Fclose};
	if (file.id < 0) {
		throw std::runtime_error("cannot open HDF5 file " + path.filename().string());
	}

	// group path -> dataset names in it
	std::map<std::string, std::vector<std::string>> groups{};
	H5Ovisit3(
		file.id, H5_INDEX_NAME, H5_ITER_INC,
		[](hid_t, const char* name, const H5O_info2_t* info, void* op) -> herr_t {
			if (info->type == H5O_TYPE_DATASET) {
				const std::string full{name};
				const auto slash = full.rfind('/');
				auto& g = (*static_cast<std::map<std::string, std::vector<std::string>>*>(op))
					[slash == std::string::npos ? "" : full.substr(0, slash)];
				g.push_back(slash == std::string::npos ? full : full.substr(slash + 1));
			}
			return 0;
		},
		&groups, H5O_INFO_BASIC);

	std::unordered_map<std::string, immediate_dict> result{};

	for (const auto& [group, names] : groups) {
		const auto prefix = group.empty() ? std::string{} : group + "/";
		const auto time_raw = readVector<double>(file.id, prefix + "time", H5T_NATIVE_DOUBLE);
		if (time_raw.empty()) {
			continue;
		}

		const auto time_units = readStringAttribute(file.id, prefix + "time", "units");
		const auto parsed_scale = parseTimeUnits(time_units);
		if (!time_units.empty() && !parsed_scale) {
			spdlog::warn("unknown time units '{}' in {}time, guessing resolution", time_units, prefix);
		}
		const auto scale = parsed_scale.value_or(guessTimeScale(time_raw.front()));

		std::vector<time_t> time(time_raw.size());
		std::ranges::transform(time_raw, time.begin(), [&scale](double t) {
			return scale.epoch + static_cast<time_t>(std::floor(t * scale.seconds_per_tick));
		});

		const auto group_attr = readStringAttribute(file.id, group, "name");
		const auto group_label = group_attr.empty() ? group : group_attr;
		const auto [group_name, group_unit] = stripUnit(group_label);

		std::vector<std::string> added{};
		for (const auto& name : names) {
			if (name == "time") {
				continue;
			}

			const auto values = readVector<double>(file.id, prefix + name, H5T_NATIVE_DOUBLE);
			if (values.size() != time.size()) {
				spdlog::debug("skipping HDF5 dataset {}{}: not a numeric series matching time", prefix, name);
				continue;
			}

			auto& dict = result[prefix + name];
			const auto name_attr = readStringAttribute(file.id, prefix + name, "name");
			const auto [series_name, series_unit] = stripUnit(name_attr.empty() ? name : name_attr);
			const auto units_attr = readStringAttribute(file.id, prefix + name, "units");
			dict.name = !name_attr.empty() ? series_name
			          : group_label.empty() ? series_name
			                                : group_label + "/" + series_name;
			dict.unit = !units_attr.empty() ? units_attr : series_unit;
			dict.data.reserve(values.size());
			for (size_t i = 0; i < values.size(); ++i) {
				dict.data.emplace_back(time[i], values[i]);
			}
			added.push_back(prefix + name);
		}

		// a group with a single series (e.g. "<group>/value") is shown as the group alone,
		// unless the series has its own name
		if (added.size() == 1 && !group_label.empty() && readStringAttribute(file.id, added.front(), "name").empty()) {
			auto& dict = result.at(added.front());
			dict.name = group_name;
			if (dict.unit.empty()) {
				dict.unit = group_unit;
			}
		}
	}

	if (result.empty()) {
		spdlog::error("no time series found in {} (expected a group with a 'time' dataset)", path.filename().string());
	}

	return result;
}
