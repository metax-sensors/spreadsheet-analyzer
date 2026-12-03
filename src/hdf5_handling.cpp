#include "hdf5_handling.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <vector>

#include "hdf5.h"
#include "spdlog/spdlog.h"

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

	// String attribute "name" of the object at `path` (fixed or variable length), empty if absent.
	auto readNameAttribute(hid_t file, const std::string& path) -> std::string {
		const auto obj_path = path.empty() ? std::string{"/"} : path;
		if (H5Aexists_by_name(file, obj_path.c_str(), "name", H5P_DEFAULT) <= 0) {
			return {};
		}

		const h5_handle attr{H5Aopen_by_name(file, obj_path.c_str(), "name", H5P_DEFAULT, H5P_DEFAULT), H5Aclose};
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

	// Epoch timestamps of unknown resolution -> seconds, judged by magnitude.
	auto toSeconds(int64_t t) -> time_t {
		const auto a = t < 0 ? -t : t;
		if (a > 100'000'000'000'000'000) return static_cast<time_t>(t / 1'000'000'000);
		if (a > 100'000'000'000'000) return static_cast<time_t>(t / 1'000'000);
		if (a > 100'000'000'000) return static_cast<time_t>(t / 1'000);
		return static_cast<time_t>(t);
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
		const auto time_raw = readVector<int64_t>(file.id, prefix + "time", H5T_NATIVE_INT64);
		if (time_raw.empty()) {
			continue;
		}

		std::vector<time_t> time(time_raw.size());
		std::ranges::transform(time_raw, time.begin(), toSeconds);

		const auto group_attr = readNameAttribute(file.id, group);
		const auto group_label = group_attr.empty() ? group : group_attr;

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
			const auto name_attr = readNameAttribute(file.id, prefix + name);
			dict.name = !name_attr.empty() ? name_attr
			          : group_label.empty() ? name
			                                : group_label + "/" + name;
			dict.data.reserve(values.size());
			for (size_t i = 0; i < values.size(); ++i) {
				dict.data.emplace_back(time[i], values[i]);
			}
			added.push_back(prefix + name);
		}

		// a group with a single series (e.g. "<group>/value") is shown as the group alone,
		// unless the series has its own name
		if (added.size() == 1 && !group_label.empty() && readNameAttribute(file.id, added.front()).empty()) {
			result.at(added.front()).name = group_label;
		}
	}

	if (result.empty()) {
		spdlog::error("no time series found in {} (expected a group with a 'time' dataset)", path.filename().string());
	}

	return result;
}
