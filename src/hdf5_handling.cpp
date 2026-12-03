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
			dict.name = prefix + name;
			dict.data.reserve(values.size());
			for (size_t i = 0; i < values.size(); ++i) {
				dict.data.emplace_back(time[i], values[i]);
			}
			added.push_back(prefix + name);
		}

		// a group with a single series (e.g. "<group>/value") is named after the group alone
		if (added.size() == 1 && !group.empty() && !result.contains(group)) {
			auto node = result.extract(added.front());
			node.key() = group;
			node.mapped().name = group;
			result.insert(std::move(node));
		}
	}

	if (result.empty()) {
		spdlog::error("no time series found in {} (expected a group with a 'time' dataset)", path.filename().string());
	}

	return result;
}
