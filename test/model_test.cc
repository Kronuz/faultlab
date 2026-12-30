// SPDX-License-Identifier: MIT
// Copyright © 2026 Germán Méndez Bravo (Kronuz)

// faultfs against strata's model, each case of strata's test/faultfs_test.cc (strata:94d73236):
// synced data and namespace survive a crash; unsynced data and namespace changes survive or not,
// per sector and per op, both outcomes reachable; faults fire before or after their effect; a
// failed sync drops unsynced bytes; capacity and short writes; stale handles; the owner locks;
// ordering points. Then plain and full syncs, one case per sync call.
#ifndef FAULTLAB_CHECK_COUNTS
#define FAULTLAB_CHECK_COUNTS 1
#endif
#include "faultlab/faultfs.h"

#include "completion/posix_sync.h"

#include "check.h"

#include <condition_variable>
#include <cstdio>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace ff = kronuz::faultlab;
namespace j = kronuz::journal;
using ff::filesystem;
using ff::io;
using ff::op;

// strata's owner-lock case expects EAGAIN where faultlab documents EWOULDBLOCK: one value.
static_assert(EAGAIN == EWOULDBLOCK);

namespace {

bool exists(filesystem& fs, const std::string& name) {
	for (const auto& n : fs.list()) {
		if (n == name) { return true; }
	}
	return false;
}

// A foreign File whose sync() runs `on_sync`: another thread's call between an ordering point's
// steps, while faultfs holds no lock.
struct injector final : j::File {
	std::function<void()> on_sync;
	std::uint64_t size() override { return 0; }
	std::size_t read_at(std::uint64_t, std::span<char>) override { return 0; }
	std::size_t write_at(std::uint64_t, std::string_view b) override { return b.size(); }
	void truncate(std::uint64_t) override {}
	void sync() override { on_sync(); }
};

// A foreign File whose sync() fails with EIO.
struct thrower final : j::File {
	std::uint64_t size() override { return 0; }
	std::size_t read_at(std::uint64_t, std::span<char>) override { return 0; }
	std::size_t write_at(std::uint64_t, std::string_view b) override { return b.size(); }
	void truncate(std::uint64_t) override {}
	void sync() override { throw std::system_error(EIO, std::generic_category(), "foreign sync"); }
};

// Every outcome a crash of `fs` can reach: each coin sequence crash() can draw, enumerated depth
// first (a sequence past its prefix draws false), on a snapshot per sequence.
std::set<std::string> reachable(const filesystem& fs, const std::function<std::string(filesystem&)>& outcome) {
	std::set<std::string> out;
	std::vector<bool> prefix;
	for (;;) {
		std::vector<bool> drawn;
		auto copy = fs.snapshot();
		ff::detail::crash_access::crash(copy, 0, [&](ff::detail::coin_site, op) -> std::optional<bool> {
			drawn.push_back(drawn.size() < prefix.size() && prefix[drawn.size()]);
			return drawn.back();
		});
		out.insert(outcome(copy));
		while (!drawn.empty() && drawn.back()) { drawn.pop_back(); }
		if (drawn.empty()) { return out; }
		drawn.back() = true;
		prefix = std::move(drawn);
	}
}

// The drop oracle: `n` ordering points on sequenced threads, each one's open and check an event
// in any interleaving (opens in order, each check after its open), an op after each open and,
// optionally, after each check; the `fail` subset fails before its effect, at its directory check
// or in a listed file's stage. A failed point that staged nothing must leave the crash model as if
// it never happened, and one that staged as if it returned: the reachable outcomes equal those of
// the same ops run in sequence with only the kept points.
namespace drop_oracle {

// The op after each event: even and odd create every time and write every other time; split
// writes every other time and pushes, with no write since, in between.
enum class kind { name, write, push, mixed, even, odd, split };
const char* const kind_names[] = {"name", "write", "push", "mixed", "even", "odd", "split"};

// How the failing points fail: at the directory check, listing nothing (dir) or h, staged first
// (dir_h); or in the stage of g, listed after h if stage_h (stage).
enum class how { dir, dir_h, stage };
const char* const how_names[] = {"dir", "dir_h", "stage"};

struct config {
	int n;
	std::vector<int> events;  // i < n: point i opens; n + i: point i checks
	unsigned fail;  // bit i: point i fails before its effect
	kind k;
	bool check_ops;  // an op after each check too
	bool stage_h;  // kept ordering points list h, written and unsynced, and stage it at their check
	bool pre_push;  // f written and synced before the points
	int tail;  // after them: 0 nothing, 1 a create and a write, 2 an ordering point and then those
	ff::flush_mode mode;
	bool barrier;  // the kept points are sync_data on g (F_BARRIERFSYNC), else ordering points
	how by;
	bool fails(int i) const { return fail >> i & 1; }
	// Whether point i lists h: a kept one if stage_h, a failing one if it fails otherwise than dir.
	bool lists_h(int i) const { return stage_h && (!fails(i) || by != how::dir); }
	// Whether the op after event j syncs f.
	bool syncs(int j) const { return k == kind::push || k == kind::mixed || (k == kind::split && j % 2 == 1); }
	// Whether a full sync in point i's call settles its mark before its check: no drop takes a
	// settle back (docs/mechanisms/crash-model.md, "A failed ordering point").
	bool settled(int i) const {
		bool open = false;
		for (int j = 0; j < 2 * n && mode == ff::flush_mode::full; ++j) {
			const int e = events[std::size_t(j)];
			if (e == n + i) { return false; }
			open = open || e == i;
			if (open && (e < n || check_ops) && syncs(j)) { return true; }
		}
		return false;
	}
	// Whether point i runs in the reference: one that staged before it failed, or whose mark a
	// settle took, ran in effect.
	bool kept(int i) const { return !fails(i) || lists_h(i) || settled(i); }
	std::string str() const {
		std::string s = "n=" + std::to_string(n) + " events=";
		for (int e : events) { s += (e < n ? "o" : "c") + std::to_string(e % n); }
		s += " fail=";
		for (int i = 0; i < n; ++i) { s += (fail >> i & 1) ? 'F' : '.'; }
		s += std::string(" op=") + kind_names[int(k)] + (check_ops ? " checkops" : "") + (stage_h ? " stage_h" : "") + (pre_push ? " prepush" : "") + " tail=" + std::to_string(tail);
		s += mode == ff::flush_mode::plain ? " plain" : " full";
		return s + (barrier ? " kept=sync_data" : " kept=order") + " how=" + how_names[int(by)];
	}
	// What the reference runs, the key its outcomes are memoized by: per event, whether a point
	// runs and whether an op follows, then what the points and ops are.
	std::string reference() const {
		std::string s;
		for (int j = 0; j < 2 * n; ++j) {
			const int e = events[std::size_t(j)];
			s += e < n && kept(e) ? (lists_h(e) ? 'H' : 'P') : '-';
			s += e < n || check_ops ? 'o' : '-';
		}
		s += char('0' + int(k));
		s += stage_h ? 'h' : '-';
		s += pre_push ? 'p' : '-';
		s += char('0' + tail);
		s += mode == ff::flush_mode::plain ? 'l' : 'f';
		return s + (barrier ? 'b' : 'o');
	}
};

struct world {
	filesystem fs;
	io d{fs};
	std::unique_ptr<j::File> f, g, h;
};

std::string sectors(filesystem& fs, const std::string& name) {
	const std::string v(fs.view(name));
	std::string s;
	for (std::size_t at = 0; at < v.size(); at += 512) { s += v[at] ? v[at] : '0'; }
	return s;
}

// The names but f, g and h, then f's and h's first byte per sector.
std::string outcome(filesystem& fs) {
	std::string s;
	bool has_f = false;
	for (const auto& n : fs.list()) {
		has_f = has_f || n == "f";
		if (n != "f" && n != "g" && n != "h") { s += n + ","; }
	}
	s += '|';
	s += has_f ? sectors(fs, "f") : "-";
	return s + "|h" + (exists(fs, "h") ? sectors(fs, "h") : "-");
}

void setup(world& w, const config& c) {
	w.f = w.d.create_exclusive("f");
	w.g = w.d.create_exclusive("g");
	w.h = w.d.create_exclusive("h");
	w.f->write_at(0, std::string(1024, 'o'));
	w.f->sync();
	w.g->sync();
	w.h->sync();
	w.d.sync_directory();
	w.fs.set_flush_mode(c.mode, ff::sync_platform::macos);
	if (c.stage_h) { w.h->write_at(0, std::string(512, 'h')); }
	if (c.pre_push) {
		w.f->write_at(0, std::string(1024, 'p'));
		w.f->sync();
	}
}

// The op after event `j`.
void op_after(world& w, const config& c, int j) {
	const char ch = char('a' + j);
	if (c.k == kind::name || c.k == kind::mixed || c.k == kind::even || c.k == kind::odd) { w.d.create_exclusive(std::string("n") + ch); }
	const bool writes = c.k == kind::even || c.k == kind::split ? j % 2 == 0 : c.k == kind::odd ? j % 2 == 1 : c.k != kind::name;
	if (writes) { w.f->write_at(std::uint64_t(j % 2) * 512, std::string(512, ch)); }
	if (c.syncs(j)) { w.f->sync(); }
}

void tail(world& w, const config& c) {
	if (c.tail == 2) { w.d.order_files_and_directory({}); }
	if (c.tail >= 1) {
		w.d.create_exclusive("z");
		w.f->write_at(512, std::string(512, 'z'));
	}
}

// Point i's thread opens its point at event open_at[i], runs the op after it, and checks at
// event check_at[i], listing h as lists_h says, then g if it fails in a stage.
bool in_flight(world& w, const config& c) {
	setup(w, c);
	std::vector<int> open_at(std::size_t(c.n)), check_at(std::size_t(c.n));
	for (int j = 0; j < 2 * c.n; ++j) {
		const int e = c.events[std::size_t(j)];
		(e < c.n ? open_at : check_at)[std::size_t(e % c.n)] = j;
	}
	auto ordering = [&](int i) { return c.fails(i) || !c.barrier; };
	const bool in_stage = c.by == how::stage;
	// Rules stop at the first that fires, so the k-th failing check, call c_k, has nth c_k - k. A
	// point failing in a stage never reaches its check; its rule is armed as its stage starts.
	int call = 0, failing = 0;
	for (int e : c.events) {
		if (e < c.n || !ordering(e - c.n) || (in_stage && c.fails(e - c.n))) { continue; }
		++call;
		if (c.fails(e - c.n)) { w.fs.add_fault({op::sync_directory, std::uint64_t(call - failing++), EIO}); }
	}
	std::mutex m;
	std::condition_variable cv;
	int step = 0;
	auto wait_for = [&](int s) {
		std::unique_lock lock(m);
		cv.wait(lock, [&] { return step == s; });
	};
	auto advance = [&] {
		{
			std::lock_guard lock(m);
			++step;
		}
		cv.notify_all();
	};
	std::vector<char> threw(std::size_t(c.n), 0);
	std::vector<std::thread> threads;
	for (int i = 0; i < c.n; ++i) {
		threads.emplace_back([&, i] {
			const int o = open_at[std::size_t(i)], k = check_at[std::size_t(i)];
			wait_for(o);
			if (!ordering(i)) {
				w.g->sync_data();
				op_after(w, c, o);
				advance();
				wait_for(k);
			} else {
				injector window;
				window.on_sync = [&] {
					op_after(w, c, o);
					advance();
					wait_for(k);
					if (in_stage && c.fails(i)) { w.fs.add_fault({op::sync, c.lists_h(i) ? 2u : 1u, EIO}); }  // g's stage, after h's
				};
				std::vector<j::File*> listed{&window};
				if (c.lists_h(i)) { listed.push_back(w.h.get()); }
				if (in_stage && c.fails(i)) { listed.push_back(w.g.get()); }
				try {
					w.d.order_files_and_directory(listed);
				} catch (const std::system_error&) { threw[std::size_t(i)] = 1; }
			}
			if (c.check_ops) { op_after(w, c, k); }
			advance();
		});
	}
	for (auto& t : threads) { t.join(); }
	bool ok = true;
	for (int i = 0; i < c.n; ++i) { ok = ok && bool(threw[std::size_t(i)]) == c.fails(i); }
	tail(w, c);
	return ok;
}

// The same events in sequence: a kept point runs whole at its open, a failed one not at all.
void without_failed(world& w, const config& c) {
	setup(w, c);
	for (int j = 0; j < 2 * c.n; ++j) {
		const int e = c.events[std::size_t(j)];
		if (e < c.n && c.kept(e)) {
			if (c.barrier && !c.fails(e)) {
				w.g->sync_data();
			} else {
				std::vector<j::File*> listed;
				if (c.lists_h(e)) { listed.push_back(w.h.get()); }
				w.d.order_files_and_directory(listed);
			}
		}
		if (e < c.n || c.check_ops) { op_after(w, c, j); }
	}
	tail(w, c);
}

// Every event sequence of n points: opens in order, each check after its open.
void schedules(int n, std::vector<int>& cur, int opened, unsigned checked, std::vector<std::vector<int>>& out) {
	if (int(cur.size()) == 2 * n) {
		out.push_back(cur);
		return;
	}
	if (opened < n) {
		cur.push_back(opened);
		schedules(n, cur, opened + 1, checked, out);
		cur.pop_back();
	}
	for (int i = 0; i < opened; ++i) {
		if (checked >> i & 1) { continue; }
		cur.push_back(n + i);
		schedules(n, cur, opened, checked | 1u << i, out);
		cur.pop_back();
	}
}


// FNV-1a: a shard holds the same configs on every platform.
std::uint64_t fnv(const std::string& s) {
	std::uint64_t h = 14695981039346656037ull;
	for (const char ch : s) { h = (h ^ std::uint8_t(ch)) * 1099511628211ull; }
	return h;
}

// Every config up to three points whose reference falls in `shard` of `shards` (by its hash, so
// each reference runs once); prints the first differences, returns their count.
int differences(unsigned shard, unsigned shards) {
	int configs = 0, differ = 0, settled = 0;
	int by_how[3] = {};
	std::map<std::string, std::set<std::string>> references;
	for (int n = 1; n <= 3; ++n) {
		std::vector<std::vector<int>> all;
		std::vector<int> cur;
		schedules(n, cur, 0, 0, all);
		for (const auto& events : all) {
			for (unsigned fail = 0; fail < (1u << n); ++fail) {
				for (kind k : {kind::name, kind::write, kind::push, kind::mixed, kind::even, kind::odd, kind::split}) {
					for (bool check_ops : {false, true}) {
						for (bool stage_h : {false, true}) {
							for (bool pre_push : {false, true}) {
								for (int t = 0; t < 3; ++t) {
									for (auto [mode, barrier] : {std::pair{ff::flush_mode::full, false}, std::pair{ff::flush_mode::plain, false}, std::pair{ff::flush_mode::plain, true}}) {
										if (stage_h && (mode == ff::flush_mode::full || barrier)) { continue; }  // a full sync settles h before any stage
										for (how by : {how::dir, how::dir_h, how::stage}) {
											if (by != how::dir && (!fail || (by == how::dir_h && !stage_h))) { continue; }  // the same config as dir
											const config c{n, events, fail, k, check_ops, stage_h, pre_push, t, mode, barrier, by};
											const std::string key = c.reference();
											if (fnv(key) % shards != shard) { continue; }
											++configs;
											++by_how[int(by)];
											for (int i = 0; i < n; ++i) {
												if (c.fails(i) && c.settled(i)) {
													++settled;
													break;
												}
											}
											world a;
											if (!in_flight(a, c)) {
												std::fprintf(stderr, "%s: a point's call failed otherwise than its fault\n", c.str().c_str());
												++differ;
												continue;
											}
											auto [ref, fresh] = references.try_emplace(key);
											if (fresh) {
												world b;
												without_failed(b, c);
												ref->second = reachable(b.fs, outcome);
											}
											const auto got = reachable(a.fs, outcome);
											const auto& want = ref->second;
											if (got == want) { continue; }
											if (++differ > 8) { continue; }
											std::string extra, missing;
											for (const auto& o : got) { extra += want.count(o) ? "" : " [" + o + "]"; }
											for (const auto& o : want) { missing += got.count(o) ? "" : " [" + o + "]"; }
											std::fprintf(stderr, "%s: model only%s; reference only%s\n", c.str().c_str(), extra.c_str(), missing.c_str());
										}
									}
								}
							}
						}
					}
				}
			}
		}
	}
	std::printf("drop oracle shard %u/%u: %d configs (dir %d, dir_h %d, stage %d), %zu references, %d differ (%d with a failing point a full sync in its call settled)\n", shard, shards, configs, by_how[0], by_how[1], by_how[2], references.size(), differ, settled);
	return differ;
}

}  // namespace drop_oracle

}  // namespace

// No argument: every case and the whole drop oracle. `cases`: every case but the oracle.
// `oracle K N`: the oracle's shard K of N alone (CMakeLists.txt runs each as its own test).
int main(int argc, char** argv) {
	using faultlab_test::run;
	std::setvbuf(stdout, nullptr, _IOLBF, 0);  // each case's line out before a crash in the next
	const std::string mode = argc > 1 ? argv[1] : "";
	const auto oracle = [](unsigned shard, unsigned shards) {
		run("a dropped ordering point leaves the crash model as if it never happened: up to three in flight, every interleaving of opens, checks and ops, every failing subset, failing at the check or in a stage", [&] {
			CHECK(drop_oracle::differences(shard, shards) == 0);
		});
	};
	if (mode == "oracle" && argc == 4) {
		oracle(unsigned(std::stoul(argv[2])), unsigned(std::stoul(argv[3])));
		return faultlab_test::verdict();
	}
	if (!mode.empty() && mode != "cases") {
		std::fprintf(stderr, "usage: %s [cases | oracle K N]\n", argv[0]);
		return 2;
	}

	run("synced data and a synced directory survive every crash", [] {
		for (std::uint64_t seed = 0; seed < 50; ++seed) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("a");
			CHECK(f->write_at(0, std::string(2000, 'x')) == 2000);
			f->sync();
			d.sync_directory();
			fs.crash(seed);
			CHECK(exists(fs, "a") && fs.view("a") == std::string(2000, 'x'));
		}
	});
	run("unsynced bytes: per sector old or new, past the durable size new or zeros, every outcome", [] {
		std::set<std::string> outcomes;
		for (std::uint64_t seed = 0; seed < 400; ++seed) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("a");
			f->write_at(0, std::string(512, 'o'));
			f->sync();
			d.sync_directory();
			f->write_at(0, std::string(1024, 'n'));
			fs.crash(seed);
			const std::string v(fs.view("a"));
			CHECK(v.size() == 512 || v.size() == 1024);
			CHECK(v.substr(0, 512) == std::string(512, 'o') || v.substr(0, 512) == std::string(512, 'n'));
			if (v.size() == 1024) { CHECK(v.substr(512) == std::string(512, 'n') || v.substr(512) == std::string(512, '\0')); }
			outcomes.insert(v.size() == 512 ? std::string(1, v[0]) : std::string(1, v[0]) + (v[600] ? "n" : "0"));
		}
		CHECK(outcomes.size() == 6);  // at 512: o, n; at 1024: o or n, then n or zeros
	});
	run("unsynced creates may vanish", [] {
		bool kept = false, lost = false;
		for (std::uint64_t seed = 0; seed < 100; ++seed) {
			filesystem fs;
			io d(fs);
			d.create_exclusive("new")->sync();
			fs.crash(seed);
			(exists(fs, "new") ? kept : lost) = true;
		}
		CHECK(kept && lost);
	});
	run("a rename is atomic: the destination holds the old file or the new one", [] {
		bool old_seen = false, new_seen = false;
		for (std::uint64_t seed = 0; seed < 100; ++seed) {
			filesystem fs;
			io d(fs);
			auto a = d.create_exclusive("m");
			a->write_at(0, "old");
			a->sync();
			auto b = d.create_exclusive("m.tmp");
			b->write_at(0, "new");
			b->sync();
			d.sync_directory();
			d.replace("m.tmp", "m");
			fs.crash(seed);
			CHECK(exists(fs, "m"));
			const std::string v(fs.view("m"));
			CHECK(v == "old" || v == "new");
			(v == "old" ? old_seen : new_seen) = true;
			if (v == "new") { CHECK(!exists(fs, "m.tmp")); }
		}
		CHECK(old_seen && new_seen);
	});
	run("faults before and after their effect; a failed sync drops the unsynced bytes", [] {
		filesystem fs;
		io d(fs);
		fs.add_fault({op::create, 1, EIO, false});
		CHECK_ERRNO(d.create_exclusive("x"), EIO);
		CHECK(!exists(fs, "x"));
		fs.add_fault({op::create, 1, EIO, true});
		CHECK_ERRNO(d.create_exclusive("y"), EIO);
		CHECK(exists(fs, "y"));
		fs.clear_faults();
		auto f = d.open_existing("y");
		f->write_at(0, "data");
		fs.add_fault({op::sync, 1, EIO, false});
		CHECK_ERRNO(f->sync(), EIO);
		CHECK(f->size() == 0);  // the unsynced bytes are gone
		f->write_at(0, "again");
		f->sync();  // a later sync succeeds
		CHECK(fs.view("y") == "again");
		fs.add_fault({op::sync_directory, 1, EIO, false});
		CHECK_ERRNO(d.sync_directory(), EIO);
	});
	run("a failed sync with keep: pages read as written, clean and not durable", [] {
		for (std::uint64_t seed = 0; seed < 8; ++seed) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("k");
			f->write_at(0, std::string(100, 'a'));
			f->sync();
			d.sync_directory();
			f->write_at(100, std::string(3 * 4096, 'b'));  // pages 0 to 3
			fs.add_fault({op::sync, 1, EIO, false, true});
			CHECK_ERRNO(f->sync(), EIO);
			CHECK(fs.view("k").size() == 100 + 3 * 4096);  // still cached
			f->write_at(3 * 4096 + 100, "c");  // dirties page 3 only
			f->sync();
			fs.crash(seed);
			const std::string after(fs.view("k"));
			CHECK(after.size() == 3 * 4096 + 101);
			CHECK(after.substr(0, 100) == std::string(100, 'a') && after.substr(100, 3 * 4096 - 100) == std::string(3 * 4096 - 100, '\0'));
			CHECK(after.substr(3 * 4096) == std::string(100, 'b') + "c");
			// A truncate below the lost pages drops them: the next sync writes what reads return.
			auto g = d.open_existing("k");
			g->write_at(0, std::string(8192, 'd'));
			fs.add_fault({op::sync, 1, EIO, false, true});
			CHECK_ERRNO(g->sync(), EIO);
			g->truncate(50);
			g->sync();
			fs.crash(seed);
			CHECK(fs.view("k") == std::string(50, 'd'));
		}
	});
	run("capacity and short writes", [] {
		filesystem fs(1000);
		io d(fs);
		auto f = d.create_exclusive("c");
		CHECK(f->write_at(0, std::string(800, 'a')) == 800);
		CHECK_ERRNO(f->write_at(800, std::string(300, 'b')), ENOSPC);
		CHECK(f->write_at(100, std::string(300, 'b')) == 300);  // overwriting needs no space
		fs.short_writes(7);
		CHECK(f->write_at(0, std::string(100, 'z')) == 7);
	});
	run("stale handles and the owner lock", [] {
		filesystem fs;
		io d(fs);
		auto lock = d.acquire_owner(true);
		CHECK_ERRNO(d.acquire_owner(false), EAGAIN);
		auto f = d.create_exclusive("s");
		d.sync_directory();
		fs.crash(1);
		CHECK_ERRNO(f->size(), EIO);
		auto again = d.acquire_owner(false);  // the crash released it
		CHECK_ERRNO(d.open_existing("missing"), ENOENT);
		CHECK_ERRNO(d.create_exclusive("s"), EEXIST);
		d.remove("missing");  // idempotent
	});
	run("the directory lock: writes nothing, busy while held, released by its lock and a crash", [] {
		filesystem fs;
		io d(fs);
		const auto before = fs.mutations();
		{
			auto lock = d.acquire_directory_owner();
			CHECK_ERRNO(d.acquire_directory_owner(), EWOULDBLOCK);
			CHECK(fs.list().empty() && fs.mutations() == before);
		}
		auto lock = d.acquire_directory_owner();
		fs.crash(2);
		auto again = d.acquire_directory_owner();  // the crash released it
	});
	run("an ordering point: a later rename survives only with every staged byte and name", [] {
		int renamed = 0, lost = 0, kept_staged_only = 0;
		for (std::uint64_t seed = 0; seed < 400; ++seed) {
			filesystem fs;
			io d(fs);
			auto data = d.create_exclusive("data");
			CHECK(data->write_at(0, std::string(3000, 'd')) == 3000);
			auto tmp = d.create_exclusive("m.tmp");
			CHECK(tmp->write_at(0, std::string(700, 'm')) == 700);
			std::vector<j::File*> staged{data.get(), tmp.get()};
			d.order_files_and_directory(staged);
			d.replace("m.tmp", "m");
			fs.crash(seed);
			if (exists(fs, "m")) {
				++renamed;
				CHECK(exists(fs, "data") && fs.view("data") == std::string(3000, 'd'));
				CHECK(fs.view("m") == std::string(700, 'm'));
			} else if (exists(fs, "data")) {
				++kept_staged_only;
			} else {
				++lost;
			}
		}
		CHECK(renamed > 0 && lost > 0 && kept_staged_only > 0);
		for (std::uint64_t seed = 0; seed < 50; ++seed) {
			filesystem fs;
			io d(fs);
			auto data = d.create_exclusive("data");
			CHECK(data->write_at(0, std::string(3000, 'd')) == 3000);
			std::vector<j::File*> staged{data.get()};
			d.order_files_and_directory(staged);
			d.sync_directory();
			fs.crash(seed);
			CHECK(exists(fs, "data") && fs.view("data") == std::string(3000, 'd'));
		}
	});
	run("the barrier's second phase: a file synced after the point makes the staged bytes durable", [] {
		for (std::uint64_t seed = 0; seed < 100; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			d.sync_directory();
			auto data = d.create_exclusive("data");
			CHECK(data->write_at(0, std::string(3000, 'd')) == 3000);
			std::vector<j::File*> staged{data.get()};
			d.order_files_and_directory(staged);
			auto later = d.create_exclusive("later");
			CHECK(log->write_at(0, std::string(100, 'e')) == 100);
			log->sync_data();
			fs.crash(seed);
			CHECK(fs.view("log") == std::string(100, 'e'));
			CHECK(exists(fs, "data") && fs.view("data") == std::string(3000, 'd'));
			(void)later;
		}
	});
	run("the second phase when the log's sync fails after its effect", [] {
		for (std::uint64_t seed = 0; seed < 50; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			d.sync_directory();
			auto data = d.create_exclusive("data");
			CHECK(data->write_at(0, std::string(3000, 'd')) == 3000);
			std::vector<j::File*> staged{data.get()};
			d.order_files_and_directory(staged);
			CHECK(log->write_at(0, std::string(100, 'e')) == 100);
			fs.add_fault({op::sync, 1, EIO, true});
			CHECK_ERRNO(log->sync_data(), EIO);
			fs.crash(seed);
			CHECK(fs.view("log") == std::string(100, 'e'));
			CHECK(exists(fs, "data") && fs.view("data") == std::string(3000, 'd'));
		}
	});
	run("a write to a staged file after its point is durable only by the file's own sync", [] {
		// Two sectors, so the staged bytes alone (a quarter of the surviving crashes) are reachable.
		const std::string staged_bytes(1024, 'a'), later_bytes(1024, 'b');
		// 0: lost; else bit 1 for a staged sector, bit 2 for a later one.
		auto sectors = [&](filesystem& fs) {
			if (!exists(fs, "data")) { return 0; }
			const std::string v(fs.view("data"));
			if (v.empty()) { return 0; }
			CHECK(v.size() == 1024);
			int seen = 0;
			for (std::size_t at = 0; at + 512 <= v.size(); at += 512) {
				const std::string s = v.substr(at, 512);
				if (s == staged_bytes.substr(0, 512)) {
					seen |= 1;
				} else if (s == later_bytes.substr(0, 512)) {
					seen |= 2;
				} else {
					CHECK(s == std::string(512, '\0'));  // a sector the staged bytes never reached
					seen |= 4;
				}
			}
			return seen;
		};
		enum settle { none, directory, other_file, own };
		for (settle how : {none, directory, other_file, own}) {
			std::set<int> outcomes;
			for (std::uint64_t seed = 0; seed < 200; ++seed) {
				filesystem fs;
				io d(fs);
				auto log = d.create_exclusive("log");
				d.sync_directory();
				auto data = d.create_exclusive("data");
				CHECK(data->write_at(0, staged_bytes) == 1024);
				std::vector<j::File*> staged{data.get()};
				d.order_files_and_directory(staged);
				CHECK(data->write_at(0, later_bytes) == 1024);
				if (how == directory) { d.sync_directory(); }
				if (how == other_file) {
					CHECK(log->write_at(0, "e") == 1);
					log->sync();
				}
				if (how == own) { data->sync(); }
				fs.crash(seed);
				const int seen = sectors(fs);
				outcomes.insert(seen);
				if (how == own) { CHECK(seen == 2); }
				if (how == directory || how == other_file) { CHECK((seen & 3) && !(seen & 4)); }
			}
			if (how != own) {
				CHECK(outcomes.count(1) && outcomes.count(3));  // the staged bytes alone, and mixed with later ones
			}
		}
	});
	run("a write after the point never survives without the staged tail before it", [] {
		int later_without_staged = 0, staged_kept = 0, staged_lost = 0;
		for (std::uint64_t seed = 0; seed < 512; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			CHECK(log->write_at(0, std::string(512, 'a')) == 512);
			log->sync();
			d.sync_directory();
			CHECK(log->write_at(512, std::string(512, 'b')) == 512);  // unsynced, as a crashed writer's tail
			std::vector<j::File*> staged{log.get()};
			d.order_files_and_directory(staged);
			CHECK(log->write_at(1024, std::string(512, 'c')) == 512);
			fs.crash(seed);
			const std::string v(fs.view("log"));
			const bool b = v.size() >= 1024 && v.substr(512, 512) == std::string(512, 'b');
			const bool c = v.size() >= 1536 && v.substr(1024, 512) == std::string(512, 'c');
			later_without_staged += c && !b;
			(b ? staged_kept : staged_lost) += 1;
		}
		CHECK(later_without_staged == 0 && staged_kept > 0 && staged_lost > 0);
	});
	run("ordering points chain: no rename without its bytes, no later write without the rename", [] {
		int renamed = 0, lost = 0, later = 0;
		for (std::uint64_t seed = 0; seed < 512; ++seed) {
			filesystem fs;
			io d(fs);
			auto n = d.create_exclusive("n");
			d.sync_directory();
			auto tmp = d.create_exclusive("m.tmp");
			CHECK(tmp->write_at(0, std::string(1024, 'm')) == 1024);
			std::vector<j::File*> first{tmp.get()};
			d.order_files_and_directory(first);
			d.replace("m.tmp", "m");
			CHECK(n->write_at(0, std::string(1024, 'n')) == 1024);
			std::vector<j::File*> second{n.get()};
			d.order_files_and_directory(second);
			CHECK(n->write_at(0, std::string(512, 'o')) == 512);
			fs.crash(seed);
			const bool m = exists(fs, "m");
			if (m) { CHECK(fs.view("m") == std::string(1024, 'm')); }
			if (fs.view("n").substr(0, 512) == std::string(512, 'o')) {
				CHECK(m);
				++later;
			}
			renamed += m;
			lost += !m;
		}
		CHECK(renamed > 0 && lost > 0 && later > 0);
	});
	run("a write after the point to a file it did not stage never survives without the staged bytes", [] {
		int later = 0, none = 0;
		for (std::uint64_t seed = 0; seed < 512; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			d.sync_directory();
			auto seg = d.create_exclusive("seg");
			CHECK(seg->write_at(0, std::string(512, 's')) == 512);
			std::vector<j::File*> staged{seg.get()};
			d.order_files_and_directory(staged);
			CHECK(log->write_at(0, std::string(512, 'e')) == 512);
			fs.crash(seed);
			if (fs.view("log") == std::string(512, 'e')) {
				CHECK(exists(fs, "seg") && fs.view("seg") == std::string(512, 's'));
				++later;
			} else {
				++none;
			}
		}
		CHECK(later > 0 && none > 0);
	});
	// Plain and full syncs (filesystem::set_flush_mode), one case per call completion's PosixIO
	// makes: fsync, F_FULLFSYNC and F_BARRIERFSYNC on macOS, fsync and fdatasync on Linux.
	run("the default is full on this host: every sync persists", [] {
		filesystem fs;
		CHECK(fs.sync_call_at(ff::sync_site::file) == ff::call_for(ff::sync_site::file, ff::flush_mode::full, ff::host_platform));
		for (auto site : {ff::sync_site::file, ff::sync_site::data, ff::sync_site::directory}) {
			CHECK(ff::persists(fs.sync_call_at(site), ff::host_platform));
		}
	});
	// A file `a` durable at 512 'o' bytes, then 1024 'n' bytes synced by `sync` in `mode` on
	// `platform`: 'n' when the crash kept the sync, 'o' when it dropped it, '?' otherwise.
	auto synced_then_crashed = [](ff::flush_mode mode, ff::sync_platform platform, std::uint64_t seed, bool data, bool kill) {
		filesystem fs;
		io d(fs);
		auto f = d.create_exclusive("a");
		f->write_at(0, std::string(512, 'o'));
		f->sync();
		d.sync_directory();
		fs.set_flush_mode(mode, platform);
		f->write_at(0, std::string(1024, 'n'));
		data ? f->sync_data() : f->sync();
		if (kill) {
			fs.kill();
		} else {
			fs.crash(seed);
		}
		const std::string v(fs.view("a"));
		return v == std::string(1024, 'n') ? 'n' : v.substr(0, 512) == std::string(512, 'o') ? 'o' : '?';
	};
	run("call_for and persists by value: every site, mode and platform", [] {
		using site = ff::sync_site;
		using call = ff::sync_call;
		const site sites[] = {site::file, site::data, site::directory, site::order};
		// Per platform and mode, the call at file, data, directory and order (D198: macOS plain
		// sync_data is a barrier).
		const struct {
			ff::sync_platform platform;
			ff::flush_mode mode;
			call calls[4];
		} rows[] = {
			{ff::sync_platform::macos, ff::flush_mode::full, {call::full_fsync, call::full_fsync, call::full_fsync, call::full_fsync}},
			{ff::sync_platform::macos, ff::flush_mode::plain, {call::fsync, call::barrier_fsync, call::fsync, call::barrier_fsync}},
			{ff::sync_platform::linux_kernel, ff::flush_mode::full, {call::fsync, call::fdatasync, call::fsync, call::fsync}},
			{ff::sync_platform::linux_kernel, ff::flush_mode::plain, {call::fsync, call::fdatasync, call::fsync, call::fsync}},
			{ff::sync_platform::other, ff::flush_mode::full, {call::fsync, call::fsync, call::fsync, call::fsync}},
			{ff::sync_platform::other, ff::flush_mode::plain, {call::fsync, call::fsync, call::fsync, call::fsync}},
		};
		for (const auto& row : rows) {
			filesystem fs;
			fs.set_flush_mode(row.mode, row.platform);
			for (std::size_t i = 0; i < std::size(sites); ++i) {
				CHECK(ff::call_for(sites[i], row.mode, row.platform) == row.calls[i]);
				CHECK(fs.sync_call_at(sites[i]) == row.calls[i]);
			}
		}
		// Only F_BARRIERFSYNC and macOS's fsync stop at the drive's cache.
		for (auto platform : {ff::sync_platform::macos, ff::sync_platform::linux_kernel, ff::sync_platform::other}) {
			CHECK(ff::persists(call::fsync, platform) == (platform != ff::sync_platform::macos));
			CHECK(ff::persists(call::fdatasync, platform));
			CHECK(ff::persists(call::full_fsync, platform));
			CHECK(!ff::persists(call::barrier_fsync, platform));
		}
	});
	run("syncs_need_device_flush equals completion's for every mode and platform", [] {
		for (auto platform : {ff::sync_platform::macos, ff::sync_platform::linux_kernel, ff::sync_platform::other}) {
			for (auto mode : {ff::flush_mode::full, ff::flush_mode::plain}) {
				const j::SyncPlatform want_platform = platform == ff::sync_platform::macos ? j::SyncPlatform::macos
					: platform == ff::sync_platform::linux_kernel ? j::SyncPlatform::linux_kernel : j::SyncPlatform::other;
				const j::FlushMode want_mode = mode == ff::flush_mode::full ? j::FlushMode::full : j::FlushMode::plain;
				filesystem fs;
				fs.set_flush_mode(mode, platform);
				const io disk(fs);
				const j::IO& seam = disk;
				const bool want = j::syncs_need_device_flush(want_mode, want_platform);
				CHECK(fs.syncs_need_device_flush() == want);
				CHECK(seam.syncs_need_device_flush() == want);
			}
		}
		// The one case that needs the flush: macOS plain.
		filesystem plain;
		plain.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
		CHECK(plain.syncs_need_device_flush());
		filesystem full;  // the default mode: every sync persists
		CHECK(!full.syncs_need_device_flush());
	});
	run("macOS plain sync_data (F_BARRIERFSYNC): a turn's write survives a cut only with every earlier turn's", [] {
		// Two turns of one file, then a write to another file: a later write never survives
		// without an earlier turn, and the cut still keeps any prefix.
		std::set<std::string> seen;  // per seed, each turn's sector and the other file: kept (k) or old (o)
		for (std::uint64_t seed = 0; seed < 512; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			auto other = d.create_exclusive("other");
			CHECK(log->write_at(0, std::string(1024, 'o')) == 1024);
			CHECK(other->write_at(0, std::string(512, 'o')) == 512);
			log->sync();
			other->sync();
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			CHECK(log->write_at(0, std::string(512, 'a')) == 512);
			log->sync_data();
			CHECK(log->write_at(512, std::string(512, 'b')) == 512);
			log->sync_data();
			CHECK(other->write_at(0, std::string(512, 'c')) == 512);
			other->sync();
			fs.crash(seed);
			const std::string v(fs.view("log")), w(fs.view("other"));
			CHECK(v.size() == 1024 && w.size() == 512);
			if (v.size() != 1024 || w.size() != 512) { continue; }
			const bool a = v.substr(0, 512) == std::string(512, 'a'), b = v.substr(512) == std::string(512, 'b'), c = w == std::string(512, 'c');
			CHECK(a || v.substr(0, 512) == std::string(512, 'o'));
			CHECK(b || v.substr(512) == std::string(512, 'o'));
			CHECK(c || w == std::string(512, 'o'));
			CHECK(!b || a);  // the second turn only with the first
			CHECK(!c || (a && b));  // the other file's later write only with both turns
			seen.insert(std::string{a ? 'k' : 'o', b ? 'k' : 'o', c ? 'k' : 'o'});
		}
		CHECK(seen.count("ooo") && seen.count("koo") && seen.count("kko") && seen.count("kkk"));  // every prefix reachable
	});
	run("macOS fsync (plain): a kill keeps the synced bytes, a crash may drop them", [&] {
		filesystem fs;
		fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
		CHECK(fs.sync_call_at(ff::sync_site::file) == ff::sync_call::fsync);
		CHECK(fs.sync_call_at(ff::sync_site::data) == ff::sync_call::barrier_fsync);
		CHECK(fs.sync_call_at(ff::sync_site::directory) == ff::sync_call::fsync);
		for (bool data : {false, true}) {
			CHECK(synced_then_crashed(ff::flush_mode::plain, ff::sync_platform::macos, 0, data, true) == 'n');
			std::set<char> seen;
			for (std::uint64_t seed = 0; seed < 64; ++seed) { seen.insert(synced_then_crashed(ff::flush_mode::plain, ff::sync_platform::macos, seed, data, false)); }
			CHECK(seen.count('n') && seen.count('o'));  // both outcomes: kept and dropped
		}
	});
	run("macOS plain: a failed sync with keep loses only the pages that differ from the pushed bytes", [] {
		const std::string o(8192, 'o'), a(8192, 'a'), b(4096, 'b');
		for (std::uint64_t seed = 0; seed < 24; ++seed) {
			for (const bool whole : {true, false}) {
				filesystem fs;
				io d(fs);
				auto f = d.create_exclusive("f");
				f->write_at(0, o);
				f->sync();
				d.sync_directory();
				fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
				f->write_at(0, a);
				f->sync_data();  // pushes `a` and orders it
				f->write_at(0, b);  // page 0 differs from the pushed bytes; page 1 does not
				fs.add_fault({op::sync, 1, EIO, false, true});
				CHECK_ERRNO(f->sync(), EIO);
				CHECK(fs.view("f") == b + a.substr(0, 4096));  // kept, readable
				fs.crash(seed, {.epochs = whole ? ff::epoch_pick::all : ff::epoch_pick::coin, .sectors = whole ? ff::sector_pick::fresh : ff::sector_pick::coin});
				const std::string v(fs.view("f"));
				CHECK(v.size() == 8192);
				// The ordered bytes `a` are reachable whole, and no sector is ever `b` (written after the point).
				for (std::size_t at = 0; at + 512 <= v.size(); at += 512) { CHECK(v[at] == 'a' || v[at] == 'o'); }
				if (whole) { CHECK(v == a); }
			}
		}
	});
	// An ordering point stages in every mode and platform, so a keep fault after one measures
	// against the ordered bytes there too.
	run("a failed sync with keep after an ordering point keeps the ordered bytes reachable, in every mode", [] {
		struct row {
			ff::flush_mode mode;
			ff::sync_platform platform;
		};
		const std::string o(8192, 'o'), a(8192, 'a'), b(4096, 'b');
		for (const row r : {row{ff::flush_mode::full, ff::sync_platform::linux_kernel}, row{ff::flush_mode::plain, ff::sync_platform::linux_kernel}, row{ff::flush_mode::full, ff::sync_platform::macos}}) {
			for (std::uint64_t seed = 0; seed < 24; ++seed) {
				for (const int later : {0, 1, 2}) {  // 0: crash whole, 1: crash by coin, 2: a successful sync, then crash by coin
					filesystem fs;
					io d(fs);
					auto f = d.create_exclusive("f");
					f->write_at(0, o);
					f->sync();
					d.sync_directory();
					fs.set_flush_mode(r.mode, r.platform);
					f->write_at(0, a);
					j::File* files[] = {f.get()};
					d.order_files_and_directory(files);  // stages `a`
					f->write_at(0, b);  // page 0 differs from the ordered bytes; page 1 does not
					fs.add_fault({op::sync, 1, EIO, false, true});
					CHECK_ERRNO(f->sync(), EIO);
					CHECK(fs.view("f") == b + a.substr(0, 4096));
					if (later == 2) { f->sync(); }
					if (later == 0) {
						fs.crash(seed, {.epochs = ff::epoch_pick::all, .sectors = ff::sector_pick::fresh});
					} else {
						fs.crash(seed);
					}
					const std::string v(fs.view("f"));
					CHECK(v.size() == 8192);
					for (std::size_t at = 0; at + 512 <= v.size(); at += 512) { CHECK(v[at] == 'a' || v[at] == 'o'); }  // never `b`
					if (later != 1) { CHECK(v == a); }
				}
			}
		}
	});
	run("macOS F_FULLFSYNC (full): every crash keeps the synced bytes", [&] {
		filesystem fs;
		fs.set_flush_mode(ff::flush_mode::full, ff::sync_platform::macos);
		for (auto site : {ff::sync_site::file, ff::sync_site::data, ff::sync_site::directory, ff::sync_site::order}) { CHECK(fs.sync_call_at(site) == ff::sync_call::full_fsync); }
		for (bool data : {false, true}) {
			for (std::uint64_t seed = 0; seed < 64; ++seed) { CHECK(synced_then_crashed(ff::flush_mode::full, ff::sync_platform::macos, seed, data, false) == 'n'); }
		}
	});
	run("Linux fsync and fdatasync: plain makes the full calls, and every crash keeps the bytes", [&] {
		for (auto mode : {ff::flush_mode::plain, ff::flush_mode::full}) {
			filesystem fs;
			fs.set_flush_mode(mode, ff::sync_platform::linux_kernel);
			CHECK(fs.sync_call_at(ff::sync_site::file) == ff::sync_call::fsync);
			CHECK(fs.sync_call_at(ff::sync_site::data) == ff::sync_call::fdatasync);
			CHECK(fs.sync_call_at(ff::sync_site::directory) == ff::sync_call::fsync);
			CHECK(fs.sync_call_at(ff::sync_site::order) == ff::sync_call::fsync);
			for (bool data : {false, true}) {
				for (std::uint64_t seed = 0; seed < 64; ++seed) { CHECK(synced_then_crashed(mode, ff::sync_platform::linux_kernel, seed, data, false) == 'n'); }
			}
		}
		filesystem other;
		other.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::other);
		CHECK(other.sync_call_at(ff::sync_site::data) == ff::sync_call::fsync);
		CHECK(synced_then_crashed(ff::flush_mode::plain, ff::sync_platform::other, 7, true, false) == 'n');
	});
	run("macOS fsync of a directory (plain): a kill keeps its names, a crash may drop them", [] {
		std::set<bool> seen;
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			io d(fs);
			d.create_exclusive("a")->sync();
			d.sync_directory();
			auto again = fs.snapshot();
			again.kill();
			CHECK(exists(again, "a"));
			fs.crash(seed);
			seen.insert(exists(fs, "a"));
		}
		CHECK(seen.count(true) && seen.count(false));
	});
	run("macOS F_BARRIERFSYNC (plain ordering point): orders, persists nothing, and a plain directory sync settles nothing", [] {
		std::set<std::pair<bool, bool>> seen;  // seg holds its bytes, later exists
		for (std::uint64_t seed = 0; seed < 256; ++seed) {
			filesystem fs;
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			CHECK(fs.sync_call_at(ff::sync_site::order) == ff::sync_call::barrier_fsync);
			io d(fs);
			auto seg = d.create_exclusive("seg");
			CHECK(seg->write_at(0, std::string(512, 's')) == 512);
			std::vector<j::File*> staged{seg.get()};
			d.order_files_and_directory(staged);
			d.create_exclusive("later");
			d.sync_directory();
			fs.crash(seed);
			const bool whole = exists(fs, "seg") && fs.view("seg") == std::string(512, 's');
			const bool later = exists(fs, "later");
			CHECK(!later || whole);  // the point holds: nothing after it without what it staged
			seen.insert({whole, later});
		}
		CHECK(seen.count({false, false}) && seen.count({true, false}) && seen.count({true, true}));
	});
	run("macOS plain: an ordering point orders what a file pushed before it, device-wide", [] {
		std::set<std::pair<bool, bool>> seen;  // log holds its bytes, later exists
		for (std::uint64_t seed = 0; seed < 256; ++seed) {
			filesystem fs;
			io d(fs);
			auto log = d.create_exclusive("log");
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			CHECK(log->write_at(0, std::string(512, 'e')) == 512);
			log->sync();
			d.order_files_and_directory({});  // log is not listed
			d.create_exclusive("later");
			fs.crash(seed);
			const bool kept = fs.view("log") == std::string(512, 'e');
			const bool later = exists(fs, "later");
			CHECK(!later || kept);
			seen.insert({kept, later});
		}
		CHECK(seen.count({false, false}) && seen.count({true, false}) && seen.count({true, true}));
	});
	run("macOS plain: a pushed file written again before the point may keep that write at a cut there", [] {
		std::set<std::string> seen;
		for (std::uint64_t seed = 0; seed < 512; ++seed) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("f");
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			CHECK(f->write_at(0, std::string(512, 'a')) == 512);
			f->sync();
			CHECK(f->write_at(512, std::string(512, 'b')) == 512);
			d.order_files_and_directory({});
			CHECK(f->write_at(1024, std::string(512, 'c')) == 512);
			fs.crash(seed);
			const std::string v(fs.view("f"));
			std::string shape;
			for (std::size_t at = 0; at < v.size(); at += 512) { shape += v[at] ? v[at] : '0'; }
			CHECK(shape.find('c') == std::string::npos || shape[0] == 'a');  // no write after the point without the push before it
			seen.insert(shape);
		}
		CHECK(seen.count("0b"));  // the push lost with its point, the later write kept: a cut at the point
		CHECK(seen.count("abc") && seen.count(""));
	});
	run("a full sync after plain ones flushes the drive: every push becomes durable", [] {
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			io d(fs);
			auto a = d.create_exclusive("a");
			auto b = d.create_exclusive("b");
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			CHECK(a->write_at(0, std::string(512, 'a')) == 512);
			a->sync();
			fs.set_flush_mode(ff::flush_mode::full, ff::sync_platform::macos);
			CHECK(b->write_at(0, std::string(512, 'b')) == 512);
			b->sync();
			fs.crash(seed);
			CHECK(fs.view("a") == std::string(512, 'a'));
			CHECK(fs.view("b") == std::string(512, 'b'));
		}
	});
	run("a failed plain sync reads back what the drive holds", [] {
		filesystem fs;
		io d(fs);
		auto f = d.create_exclusive("f");
		d.sync_directory();
		fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
		CHECK(f->write_at(0, std::string(512, 'a')) == 512);
		f->sync();
		CHECK(f->write_at(512, std::string(512, 'b')) == 512);
		fs.add_fault({op::sync, 1, EIO});
		CHECK_ERRNO(f->sync(), EIO);
		CHECK(fs.view("f") == std::string(512, 'a'));  // the unsynced write dropped, the pushed bytes kept
	});
	run("full mode: a stray staged after another thread's directory sync keeps its point's bytes ahead of a later write", [] {
		std::set<std::string> seen;
		for (std::uint64_t seed = 0; seed < 256; ++seed) {
			filesystem fs;
			io d(fs);
			auto a = d.create_exclusive("a");
			CHECK(a->write_at(0, std::string(512, 'o')) == 512);
			a->sync();
			d.sync_directory();
			CHECK(a->write_at(0, std::string(512, 'A')) == 512);
			injector other;  // settles the point before `a` stages: `a` becomes a stray
			other.on_sync = [&] {
				d.create_exclusive("x");
				d.sync_directory();
			};
			std::vector<j::File*> listed{&other, a.get()};
			d.order_files_and_directory(listed);
			CHECK(a->write_at(512, std::string(512, 'X')) == 512);
			d.order_files_and_directory({});  // a new point, whose epoch is the stray's
			d.create_exclusive("later");
			fs.crash(seed);
			const std::string v(fs.view("a"));
			const bool x = v.size() > 512 && v[512] == 'X';
			CHECK(!x || v[0] == 'A');  // no crash keeps X without the stray's A
			seen.insert(std::string(1, v[0]) + (x ? "X" : ""));
		}
		CHECK(seen.count("AX") && seen.count("A"));
	});
	run("a failed ordering point drops its own mark, not one another barrier pushed meanwhile", [] {
		std::set<std::string> seen;  // each crash's names: "a" created before the other's point, "b" after
		for (std::uint64_t seed = 0; seed < 256; ++seed) {
			filesystem fs;
			io d(fs);
			injector other;  // another thread's barrier, in flight while this point's call runs
			other.on_sync = [&] {
				d.create_exclusive("a");
				d.order_files_and_directory({});
			};
			fs.add_fault({op::sync_directory, 2, EIO});  // this point fails before its effect; the other's is call 1
			std::vector<j::File*> listed{&other};
			CHECK_ERRNO(d.order_files_and_directory(listed), EIO);
			d.create_exclusive("b");
			fs.crash(seed);
			const bool a = exists(fs, "a"), b = exists(fs, "b");
			CHECK(!b || a);  // the other's point still orders "a" ahead of "b"
			seen.insert(std::string(a ? "a" : "") + (b ? "b" : ""));
		}
		CHECK(seen == (std::set<std::string>{"", "a", "ab"}));
	});
	if (mode.empty()) { oracle(0, 1); }
	run("a listed file's stage holds the point's bytes for it: a write in the call after the point opened replaces the bytes the point recorded at its open", [] {
		// h pushed, written again (order_pushed records that write at the point), then written in
		// the call: as if that last write came before the point, which records and stages it.
		auto h_bytes = [](filesystem& fs) { return exists(fs, "h") ? drop_oracle::sectors(fs, "h") : "-"; };
		std::set<std::string> outcomes[2];
		for (bool in_call : {false, true}) {
			filesystem fs;
			io d(fs);
			auto h = d.create_exclusive("h");
			h->sync();
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			h->write_at(0, std::string(512, 'a'));
			h->sync();
			h->write_at(0, std::string(512, 'b'));
			injector window;
			window.on_sync = [&] { h->write_at(0, std::string(512, 'c')); };
			if (!in_call) { window.on_sync(); }
			std::vector<j::File*> listed{&window, h.get()};
			if (!in_call) { listed.erase(listed.begin()); }
			d.order_files_and_directory(listed);
			outcomes[in_call] = reachable(fs, h_bytes);
		}
		CHECK(outcomes[0].count("c") && !outcomes[0].count("b"));
		CHECK(outcomes[1] == outcomes[0]);
	});
	run("a failed ordering point whose mark a full sync settled drops nothing, nor the point that took its place", [] {
		for (bool other_point : {false, true}) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("f");
			d.sync_directory();
			injector window;
			window.on_sync = [&] {
				f->write_at(0, "x");
				f->sync();  // full: settles what the points staged, this one's mark with it
				d.create_exclusive("a");
				if (other_point) { d.order_files_and_directory({}); }  // the first point since: same position
			};
			fs.add_fault({op::sync_directory, other_point ? 2u : 1u, EIO});
			std::vector<j::File*> listed{&window};
			CHECK_ERRNO(d.order_files_and_directory(listed), EIO);
			d.create_exclusive("b");
			const auto seen = reachable(fs, [](filesystem& state) { return std::string(exists(state, "a") ? "a" : "") + (exists(state, "b") ? "b" : ""); });
			CHECK(seen == (other_point ? std::set<std::string>{"", "a", "ab"} : std::set<std::string>{"", "a", "b", "ab"}));
		}
	});
	run("a listed foreign file whose sync fails drops its point, unless an earlier listed file staged: the crash model is as if the point never happened", [] {
		// Reference: nothing staged leaves no point; g listed first staged and keeps its point.
		auto outcome = [](filesystem& fs) {
			std::string names;
			for (const auto& n : fs.list()) { names += n + ","; }
			return drop_oracle::sectors(fs, "g") + "|" + drop_oracle::sectors(fs, "h") + "|" + names;
		};
		for (auto mode : {ff::flush_mode::plain, ff::flush_mode::full}) {
			for (bool earlier : {false, true}) {
				for (bool g_first : {false, true}) {
					for (int tail = 0; tail < 3; ++tail) {
						std::set<std::string> seen[2];
						for (bool reference : {false, true}) {
							filesystem fs;
							io d(fs);
							auto g = d.create_exclusive("g");
							auto h = d.create_exclusive("h");
							g->sync();
							h->sync();
							d.sync_directory();
							fs.set_flush_mode(mode, ff::sync_platform::macos);
							if (earlier) { d.order_files_and_directory({}); }
							h->write_at(0, std::string(512, 'h'));
							h->sync();
							g->write_at(0, std::string(512, 'g'));
							d.create_exclusive("a");
							thrower t;
							std::vector<j::File*> listed;
							if (g_first) { listed.push_back(g.get()); }
							if (!reference) {
								listed.push_back(&t);
								CHECK_ERRNO(d.order_files_and_directory(listed), EIO);
							} else if (g_first) {
								d.order_files_and_directory(listed);
							}
							d.create_exclusive("b");
							h->write_at(512, std::string(512, 'H'));
							h->sync();
							g->write_at(512, std::string(512, 'G'));
							if (tail == 2) { d.order_files_and_directory({}); }
							if (tail >= 1) {
								d.create_exclusive("z");
								h->write_at(0, std::string(512, 'z'));
							}
							seen[reference] = reachable(fs, outcome);
						}
						CHECK(seen[0] == seen[1]);
					}
				}
			}
		}
	});
	run("macOS plain sync_data orders a pushed file's later write at its point", [] {
		const std::string o(1024, 'o'), x(1024, 'x'), y(1024, 'y');
		struct row {
			ff::epoch_pick epochs;
			ff::sector_pick sectors;
			std::string want;
		};
		for (const auto& [epochs, sectors, want] : {row{ff::epoch_pick::none, ff::sector_pick::fresh, y}, row{ff::epoch_pick::all, ff::sector_pick::fresh, y}, row{ff::epoch_pick::none, ff::sector_pick::old, o}}) {
			filesystem fs;
			io d(fs);
			auto f = d.create_exclusive("f");
			auto g = d.create_exclusive("g");
			f->write_at(0, o);
			f->sync();
			g->sync();
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			f->write_at(0, x);
			f->sync();  // pushes `x`: awaits the next ordering point
			f->write_at(0, y);  // written after the push, before the point
			g->sync_data();  // the point: `y` may be kept at it, as `x` may
			fs.crash(0, {.epochs = epochs, .size = ff::size_pick::current, .sectors = sectors});
			CHECK(fs.view("f") == want);
		}
	});
	// IO::flush_device: a device cache flush, an op of its own.
	run("flush_device in plain mode makes the synced bytes durable; a sync after it may not be", [] {
		std::set<std::pair<char, char>> seen;  // the synced-before and the synced-after file: 'n' kept, 'o' dropped
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			io d(fs);
			auto a = d.create_exclusive("a");
			auto b = d.create_exclusive("b");
			a->write_at(0, std::string(512, 'o'));
			b->write_at(0, std::string(512, 'o'));
			a->sync();
			b->sync();
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			a->write_at(0, std::string(512, 'n'));
			a->sync();
			d.flush_device();
			b->write_at(0, std::string(512, 'n'));
			b->sync();
			fs.crash(seed);
			CHECK(fs.view("a") == std::string(512, 'n'));  // every crash keeps it
			seen.insert({'n', fs.view("b") == std::string(512, 'n') ? 'n' : 'o'});
		}
		CHECK(seen.size() == 2);  // the one synced after the flush survives or not
	});
	run("flush_device in plain mode makes a plain directory sync's names durable, and only those", [] {
		std::set<bool> later;
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			io d(fs);
			d.create_exclusive("a")->sync();
			d.sync_directory();  // fsync: the name waits in the drive's cache
			d.create_exclusive("later");  // never directory-synced
			d.flush_device();
			fs.crash(seed);
			CHECK(exists(fs, "a"));
			later.insert(exists(fs, "later"));
		}
		CHECK(later.count(true) && later.count(false));
	});
	run("flush_device in plain mode settles what an ordering point staged", [] {
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			io d(fs);
			auto seg = d.create_exclusive("seg");
			seg->write_at(0, std::string(512, 's'));
			std::vector<j::File*> staged{seg.get()};
			d.order_files_and_directory(staged);
			d.flush_device();
			fs.crash(seed);
			CHECK(exists(fs, "seg") && fs.view("seg") == std::string(512, 's'));
		}
	});
	// A plain flush settles the pushed names alone, in log order: a later unsynced op on the same
	// path stays for the crash to replay.
	auto flushed_states = [](auto&& setup) {
		std::set<std::string> seen;
		for (std::uint64_t seed = 0; seed < 128; ++seed) {
			filesystem fs;
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			setup(fs);
			fs.crash(seed);
			std::string state;
			for (const auto& n : fs.list()) { state += n + "=" + std::string(fs.view(n).substr(0, 1)) + " "; }
			seen.insert(state);
		}
		return seen;
	};
	auto pushed = [](io& d, const char* name, char c) {
		auto f = d.create_exclusive(name);
		f->write_at(0, std::string(512, c));
		f->sync();
	};
	run("flush_device: a pushed file renamed unsynced is under one name or the other", [&] {
		const auto seen = flushed_states([&](filesystem& fs) {
			io d(fs);
			pushed(d, "tmp", 'n');
			d.sync_directory();
			d.replace("tmp", "final");
			d.flush_device();
		});
		CHECK(seen == (std::set<std::string>{"tmp=n ", "final=n "}));
	});
	run("flush_device: a pushed file removed unsynced may be kept or not", [&] {
		const auto seen = flushed_states([&](filesystem& fs) {
			io d(fs);
			pushed(d, "a", 'n');
			d.sync_directory();
			d.remove("a");
			d.flush_device();
		});
		CHECK(seen == (std::set<std::string>{"a=n ", ""}));
	});
	run("flush_device: an unsynced remove and create over a pushed name is not made durable", [&] {
		const auto seen = flushed_states([&](filesystem& fs) {
			io d(fs);
			pushed(d, "a", 'x');
			d.sync_directory();
			d.remove("a");
			pushed(d, "a", 'y');
			d.flush_device();
		});
		CHECK(seen.count("a=x "));  // the pushed file survives a crash that loses what followed
		CHECK(seen.count("a=y "));
	});
	run("flush_device: an unsynced rename onto a pushed name may be lost, and never leaves one inode under two names", [&] {
		const auto seen = flushed_states([&](filesystem& fs) {
			io d(fs);
			pushed(d, "c", 'c');
			fs.set_flush_mode(ff::flush_mode::full, ff::sync_platform::macos);
			d.sync_directory();  // c durable
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			pushed(d, "a", 'a');
			d.sync_directory();  // a pushed
			d.replace("c", "a");  // never directory-synced
			d.flush_device();
		});
		CHECK(seen.count("a=a c=c "));
		CHECK(seen.count("a=c "));
		CHECK(!seen.count("a=c c=c "));
	});
	run("flush_device in full mode settles the pushes a plain phase left", [&] {
		const auto seen = flushed_states([&](filesystem& fs) {
			io d(fs);
			pushed(d, "a", 'n');
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::full, ff::sync_platform::macos);
			d.flush_device();
		});
		CHECK(seen == (std::set<std::string>{"a=n "}));
	});
	run("flush_device in full mode changes nothing: unflushed writes and names stay unsettled", [] {
		std::set<bool> kept;
		for (std::uint64_t seed = 0; seed < 64; ++seed) {
			filesystem fs;
			io d(fs);
			d.create_exclusive("a")->write_at(0, "x");  // never synced
			d.flush_device();
			fs.crash(seed);
			kept.insert(exists(fs, "a"));
		}
		CHECK(kept.count(true) && kept.count(false));
	});
	run("a fault on flush_device fails the call like sync_directory's, before or after its effect", [] {
		for (bool after : {false, true}) {
			filesystem fs;
			io d(fs);
			auto a = d.create_exclusive("a");
			d.sync_directory();
			fs.set_flush_mode(ff::flush_mode::plain, ff::sync_platform::macos);
			a->write_at(0, std::string(512, 'n'));
			a->sync();
			fs.add_fault({op::flush_device, 1, EIO, after});
			CHECK_ERRNO(d.flush_device(), EIO);
			CHECK(fs.operations(op::flush_device) == 1);
			std::set<bool> kept;
			for (std::uint64_t seed = 0; seed < 64; ++seed) {
				auto state = fs.snapshot();
				state.crash(seed);
				kept.insert(state.view("a") == std::string(512, 'n'));
			}
			CHECK(kept.count(true));
			CHECK(kept.count(false) == !after);  // failed before, it flushed nothing; after, it had its effect
			d.flush_device();  // the rule fired once
		}
	});
	return faultlab_test::verdict();
}
