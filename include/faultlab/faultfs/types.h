// SPDX-License-Identifier: MIT
// Copyright © 2026 Germán Méndez Bravo (Kronuz)

// faultfs's options (operations, fault rules, media faults, crash policies) and the state the
// model keeps per file (detail::inode), with the path helpers the other pieces share.
#pragma once

#include "completion/io.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kronuz::faultlab {

enum class op { write, sync, sync_directory, flush_device, create, replace, remove, truncate, link, preallocate, lease };

// Fails the `nth` (1-based) operation of `kind` counted from when the rule is added, before or
// after its effect takes place. A failed sync with `keep` leaves the unsynced pages readable and
// clean but not durable, as Linux does after a writeback error: no later sync writes them unless
// a write or truncate dirties them again.
struct fault {
	op kind;
	std::uint64_t nth = 1;
	int error = EIO;
	bool after = false;
	bool keep = false;
};

enum class media { read_error, bit_flip };

// What crash() fixes instead of flipping a coin. Every fixed pick is a state the IO contract
// allows; the default, `coin` everywhere, consumes the seed's stream as it always has.
enum class epoch_pick { coin, none, all };               // ordering points kept whole
enum class name_pick { coin, durable, all, additions };  // namespace ops the epoch cut admits
enum class size_pick { coin, durable, current, sector }; // each dirty file's size
enum class sector_pick { coin, old, fresh };             // each 512-byte sector's bytes
struct crash_policy {
	epoch_pick epochs = epoch_pick::coin;
	name_pick names = name_pick::coin;
	size_pick size = size_pick::coin;
	sector_pick sectors = sector_pick::coin;
};

// The sync calls completion's PosixIO makes, chosen by its flush mode and the platform
// (filesystem::set_flush_mode): which call a sync site makes and whether it survives a power cut.
enum class flush_mode { full, plain };
enum class sync_platform { macos, linux_kernel, other };
enum class sync_site { file, data, directory, order };  // File::sync, File::sync_data, IO::sync_directory, an ordering point
enum class sync_call { fsync, fdatasync, full_fsync, barrier_fsync };

#if defined(__APPLE__)
inline constexpr sync_platform host_platform = sync_platform::macos;
#elif defined(__linux__)
inline constexpr sync_platform host_platform = sync_platform::linux_kernel;
#else
inline constexpr sync_platform host_platform = sync_platform::other;
#endif

// macOS: full is F_FULLFSYNC everywhere; plain is fsync, and F_BARRIERFSYNC for File::sync_data
// and at an ordering point (D198). Linux: fsync, and fdatasync for File::sync_data, in either
// mode. Elsewhere: fsync.
constexpr sync_call call_for(sync_site site, flush_mode mode, sync_platform platform) {
	switch (platform) {
	case sync_platform::macos:
		if (mode == flush_mode::full) { return sync_call::full_fsync; }
		return site == sync_site::data || site == sync_site::order ? sync_call::barrier_fsync : sync_call::fsync;
	case sync_platform::linux_kernel:
		return site == sync_site::data ? sync_call::fdatasync : sync_call::fsync;
	case sync_platform::other:
		break;
	}
	return sync_call::fsync;
}

// Whether what the call covers survives a power cut: macOS's fsync leaves it in the drive's cache
// and F_BARRIERFSYNC only orders it; every other call flushes the drive.
constexpr bool persists(sync_call call, sync_platform platform) {
	switch (call) {
	case sync_call::fsync: return platform != sync_platform::macos;
	case sync_call::barrier_fsync: return false;
	case sync_call::fdatasync:
	case sync_call::full_fsync: return true;
	}
	return true;
}

class filesystem;

namespace detail {

inline constexpr std::size_t sector = 512;
inline constexpr std::size_t page = 4096;

struct inode {
	std::uint64_t id = 0;
	std::string current;  // what reads return
	std::string durable;  // what survives a crash for certain
	bool dirty = false;
	// Per ordering point (its epoch), the bytes it ordered ahead of later changes; a plain sync's
	// bytes, in the drive's cache, wait at the next point's epoch.
	std::vector<std::pair<std::size_t, std::string>> staged;
	std::vector<std::pair<std::size_t, std::string>> at_mark;  // per ordering point a later write followed, the bytes before that write
	std::uint64_t mapped = 0;  // the longest live mapping's length (a real one would fault past a cut)
	std::uint64_t mappings = 0;
	std::uint64_t reserved = 0;  // the extent preallocate reserved
	std::set<std::uint64_t> lost;  // pages a failed sync left clean but not durable (fault::keep)
	std::map<std::uint64_t, journal::LeaseMode> leases;  // by holding handle
	// Per sector a shared mapping changed: its bytes without the mapped stores. File::sync leaves
	// these sectors so (io.h promises mapped stores no durability on macOS); an ordering point or a
	// write_at over the whole sector ends it.
	std::map<std::uint64_t, std::string> unmapped;
	std::uint64_t links = 0;  // the current names naming it
	std::uint64_t refs = 0;  // the current names, durable names and logged ops naming it
	std::uint64_t counted = 0;  // its share of filesystem::used(), as last accounted

	// The newest bytes a crash cannot take back: what the ordering points staged last, else the
	// durable ones.
	const std::string& base() const { return staged.empty() ? durable : staged.back().second; }
	// What a flush makes durable: the current bytes, the lost pages keeping their base ones (zeros
	// past the base size).
	std::string flushed() const {
		std::string out = current;
		const std::string& kept = base();
		for (std::uint64_t p : lost) {
			for (std::uint64_t at = p * page; at < std::min<std::uint64_t>((p + 1) * page, out.size()); ++at) { out[at] = at < kept.size() ? kept[at] : '\0'; }
		}
		return out;
	}
	// What File::sync makes durable: the flushed bytes, each mapped sector without its stores.
	std::string synced() const {
		std::string out = flushed();
		for (const auto& [s, bytes] : unmapped) {
			const std::uint64_t at = s * sector;
			if (at < out.size()) { std::memcpy(out.data() + at, bytes.data(), std::min<std::uint64_t>(bytes.size(), out.size() - at)); }
		}
		return out;
	}
	// A write_at over [begin, end) reaches the unmapped bytes of the sectors it overlaps; a write
	// over a whole sector ends that sector's entry.
	void overwrite_unmapped(std::uint64_t begin, std::uint64_t end) {
		for (auto it = unmapped.lower_bound(begin / sector); it != unmapped.end() && it->first * sector < end;) {
			const std::uint64_t at = it->first * sector;
			if (begin <= at && at + sector <= end) {
				it = unmapped.erase(it);
				continue;
			}
			auto& bytes = it->second;
			const std::uint64_t from = std::min<std::uint64_t>(std::max(begin, at), at + bytes.size());
			const std::uint64_t to = std::min<std::uint64_t>({end, at + sector, current.size()});
			if (to > at + bytes.size()) { bytes.resize(to - at); }
			if (to > from) { std::memcpy(bytes.data() + (from - at), current.data() + from, to - from); }
			++it;
		}
	}
	// A truncate to `size` cuts the unmapped bytes with the file.
	void truncate_unmapped(std::uint64_t size) {
		unmapped.erase(unmapped.lower_bound((size + sector - 1) / sector), unmapped.end());
		if (size % sector) {
			if (auto it = unmapped.find(size / sector); it != unmapped.end()) { it->second.resize(std::min<std::uint64_t>(it->second.size(), size % sector)); }
		}
	}
	// A failed sync with `keep`: every page that differs from the base bytes is lost.
	void lose_unsynced() {
		const std::string& kept = base();
		for (std::uint64_t at = 0; at < current.size(); at += page) {
			const std::uint64_t n = std::min<std::uint64_t>(page, current.size() - at);
			if (at + n > kept.size() || std::memcmp(current.data() + at, kept.data() + at, n) != 0) { lost.insert(at / page); }
		}
	}
	// The bytes as of ordering point `epoch`: a later write never survives without that epoch.
	// At one epoch, at_mark wins: a pushed file's bytes at the point, over what it pushed.
	const std::string* as_of(std::size_t epoch) const {
		const std::string* best = nullptr;
		std::size_t at = ~std::size_t(0);
		for (const auto* v : {&at_mark, &staged}) {
			for (const auto& [e, bytes] : *v) {
				if (e >= epoch && e < at) {
					at = e;
					best = &bytes;
				}
			}
		}
		return best;
	}
	// Before a write or truncate: the bytes as of the latest ordering point, once per point.
	void note_write(std::size_t marks) {
		if (!marks) { return; }
		const std::size_t e = marks - 1;
		for (const auto& [k, b] : staged) { if (k == e) { return; } }
		for (const auto& [k, b] : at_mark) { if (k == e) { return; } }
		at_mark.emplace_back(e, flushed());
	}
	// A failed sync: the bytes no ordering point staged are dropped; what one ordered stays ordered.
	void drop_unstaged() {
		current = staged.empty() ? durable : staged.back().second;
		lost.clear();
		unmapped.clear();
		dirty = !staged.empty();  // each staged epoch stays reachable, whatever the newest holds
	}
	// Ordering point `epoch` never happened (filesystem::drop_mark): its pushes wait for the next
	// point, at whose epoch a later write was not noted, so their bytes there are recorded; its
	// bytes at the point move to the previous point that noted none; later epochs shift down.
	void forget(std::size_t epoch, bool next_point) {
		auto find = [](auto& v, std::size_t e) { return std::find_if(v.begin(), v.end(), [&](const auto& r) { return r.first == e; }); };
		const bool previous = epoch && (find(staged, epoch - 1) != staged.end() || find(at_mark, epoch - 1) != at_mark.end());
		std::optional<std::string> bytes;  // at the point: at_mark first, as in as_of
		if (const auto m = find(at_mark, epoch); m != at_mark.end()) {
			bytes = std::move(m->second);
			at_mark.erase(m);
		}
		if (const auto pushed = find(staged, epoch); pushed != staged.end()) {
			if (!bytes) { bytes = pushed->second; }
			if (find(staged, epoch + 1) != staged.end()) {
				staged.erase(pushed);  // pushed again for the next point: the later push wins, as stage() keeps it
			} else if (next_point && find(at_mark, epoch + 1) == at_mark.end()) {
				const std::string* later = as_of(epoch + 1);
				if (std::string at = later ? *later : flushed(); at != pushed->second) { at_mark.emplace_back(epoch + 1, std::move(at)); }
			}
		}
		if (bytes && epoch && !previous) { at_mark.emplace_back(epoch - 1, std::move(*bytes)); }
		for (auto* records : {&staged, &at_mark}) {
			for (auto& r : *records) { r.first -= r.first > epoch; }
		}
	}
	// Stages `bytes` ahead of the changes after ordering point `epoch`, over what it staged before.
	void stage(std::size_t epoch, std::string bytes) {
		if (!staged.empty() && staged.back().first == epoch) {
			staged.back().second = std::move(bytes);
		} else {
			staged.emplace_back(epoch, std::move(bytes));
		}
	}
	// What the ordering points staged becomes durable; a write after them stays unsynced.
	void settle() {
		durable = std::move(staged.back().second);
		staged.clear();
		dirty = flushed() != durable;
	}
	// The bytes it holds against the capacity.
	std::uint64_t footprint() const { return std::max({current.size(), durable.size(), std::size_t(reserved)}); }
	// A write or truncate dirties the pages from `begin` up to `end`.
	void touch(std::uint64_t begin, std::uint64_t end) {
		if (lost.empty() || end <= begin) { return; }
		lost.erase(lost.lower_bound(begin / page), end == ~std::uint64_t(0) ? lost.end() : lost.lower_bound((end - 1) / page + 1));
	}
};

// A shared mapping's words, folded into its inode at every call into the filesystem.
struct shared_region {
	std::shared_ptr<inode> node;
	std::vector<char> words;
};

[[noreturn]] inline void fail(int error, const char* what) { throw std::system_error(error, std::generic_category(), what); }

inline void check_name(std::string_view name) {
	if (name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos || name.find('\0') != std::string_view::npos) {
		throw std::invalid_argument("faultfs: name must be a single component");
	}
}

inline std::string join(std::string_view directory, std::string_view name) {
	return directory.empty() ? std::string(name) : std::string(directory) + "/" + std::string(name);
}

inline std::string parent(std::string_view path) {
	const auto slash = path.rfind('/');
	return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash));
}

inline std::string base(std::string_view path) {
	const auto slash = path.rfind('/');
	return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

// Where crash() flips a coin, for forcing them (crash_access).
enum class coin_site { epoch, name, size, sector };
// A forced coin's value, or nullopt to keep the flip; `kind` is the logged op at a name coin.
using coin_force = std::function<std::optional<bool>(coin_site, op kind)>;
struct crash_access;
struct model_access;

}  // namespace detail

}  // namespace kronuz::faultlab
