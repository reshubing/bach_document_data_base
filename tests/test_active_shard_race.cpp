/**
 * test_active_shard_race.cpp — active_shard 无锁并发读写 数据竞争回归测试
 *
 * 背景:
 *   DocumentCollection::active_shard 是"当前活跃分片"的句柄。写侧在 shard 写满时
 *   把整个指针整体换掉（switch_active_shard_internal 里 collection->active_shard = new_shard），
 *   读侧（GetDocument / QueryDocuments / delete 等大量路径）通过 get_active_shard()
 *   不持 collection->mutex 直接读这个指针。
 *
 *   若 active_shard 是裸 std::shared_ptr，则"写侧整体重置指针"与"读侧拷贝指针"
 *   构成对同一 shared_ptr 对象的并发读写 —— C++ 内存模型下是 data race（UB）：
 *   可能读到半更新的控制块、引用计数错乱导致旧 shard 提前析构或泄漏。
 *   MVCC 时间戳只解决"读哪个版本"，救不了这块句柄本身被撕裂。
 *
 * 本测试:
 *   起 N 个 reader 线程疯狂调用 get_active_shard() 并解引用其字段，同时主线程反复
 *   整体替换 active_shard（模拟 switch_active_shard_internal 的指针切换）。
 *
 *   - get_active_shard() 是头文件内联函数，writer 的整体赋值也在本 TU，二者都会被
 *     ThreadSanitizer 插桩，因此即使 libblend / folly 未插桩，TSan 也能捕获这处竞争。
 *   - 修复前（裸 shared_ptr）：TSan 报告 "data race" on active_shard。
 *   - 修复后（std::atomic<std::shared_ptr>）：无竞争，PASS。
 *
 * 构建&运行（TSan）:
 *   cmake -S . -B build_tsan -DCMAKE_BUILD_TYPE=Debug \
 *         -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"
 *   cmake --build build_tsan --target test_active_shard_race -j
 *   ./build_tsan/test_active_shard_race
 *
 * 退出码: 0=PASS, 非0=FAIL。TSan 命中竞争会额外打印 WARNING 并（默认）以非0退出。
 */

#include "BLEND/memory/DocumentCollectionManager.h"

#include <atomic>
#include <thread>
#include <vector>
#include <iostream>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace BLEND;

int main(int argc, char** argv) {
	int reader_threads = 8;
	int switch_rounds = 5000;
	if (argc > 1) reader_threads = std::atoi(argv[1]);
	if (argc > 2) switch_rounds = std::atoi(argv[2]);
	if (reader_threads < 1) reader_threads = 1;
	if (switch_rounds < 1) switch_rounds = 1;

	const collection_id_t kCid = 1;
	auto collection = std::make_shared<DocumentCollection>(kCid, "race_test");

	std::atomic<bool> stop{false};
	std::atomic<uint64_t> read_ok{0};
	std::atomic<uint64_t> bad{0};

	// reader：不持 collection->mutex，热路径式地读 active_shard 并解引用字段。
	// 这正是 GetDocument / QueryDocuments 的真实访问模式。
	std::vector<std::thread> readers;
	readers.reserve(reader_threads);
	for (int i = 0; i < reader_threads; ++i) {
		readers.emplace_back([&] {
			uint64_t local_ok = 0;
			while (!stop.load(std::memory_order_relaxed)) {
				std::shared_ptr<DocumentShard> s = collection->get_active_shard();
				if (!s) { bad.fetch_add(1, std::memory_order_relaxed); continue; }
				// 解引用字段：强制"读者手里的 shard 必须一直存活且完整"。
				// 若发生 use-after-free / 撕裂读，TSan/ASan 会在此附近报警。
				collection_id_t cid = s->collection_id;
				bool imm = s->immutable;
				(void)imm;
				if (cid != kCid) bad.fetch_add(1, std::memory_order_relaxed);
				++local_ok;
			}
			read_ok.fetch_add(local_ok, std::memory_order_relaxed);
		});
	}

	// writer：反复整体替换 active_shard，模拟 switch_active_shard_internal 的句柄切换。
	// 修复前是裸 shared_ptr 赋值；修复后 operator= 走原子 store。同一份源码兼容两态。
	for (int r = 0; r < switch_rounds; ++r) {
		auto ns = std::make_shared<DocumentShard>(kCid, 0);
		collection->active_shard = std::move(ns);
	}

	stop.store(true, std::memory_order_relaxed);
	for (auto& t : readers) t.join();

	std::cout << "[race-test] readers=" << reader_threads
	          << " switch_rounds=" << switch_rounds
	          << " total_reads=" << read_ok.load()
	          << " bad=" << bad.load() << std::endl;

	if (bad.load() != 0) {
		std::cerr << "FAIL: reader observed invalid/torn active_shard" << std::endl;
		return 1;
	}
	std::cout << "PASS: active_shard concurrent read/write consistent" << std::endl;
	return 0;
}
