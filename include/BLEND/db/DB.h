#pragma once

#include <set>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <vector>
#include <sys/resource.h>
#include "BLEND/file/FileReaderCache.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/memory/MemoryManager.h"
#include "BLEND/sstable/FileManager.h"
#include "BLEND/sstable/Version.h"
#include "BLEND/utils/ConcurrentList.h"
#include "BLEND/utils/wp_shared_mutex.h"

namespace BLEND
{
	class Transaction;
	class DB
	{
	public:
		DB() = delete;
		DB(const DB&) = delete;
		DB& operator=(const DB&) = delete;
		~DB();
		DB(std::shared_ptr<Options> _options);
		Transaction BeginTransaction();
		Transaction BeginReadOnlyTransaction();

		// Collection management methods
		collection_id_t AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema);
		void UpdateCollection(const std::string& collection_name, const CollectionSchema& collection_schema);
		std::shared_ptr<DocumentCollection> GetCollectionByCollectionId(collection_id_t collection_id);
		std::shared_ptr<DocumentCollection> GetCollectionByCollectionName(const std::string& collection_name);
		std::vector<std::shared_ptr<DocumentCollection>> GetAllCollections();
			void ProgressVersion(VersionEdit* edit, time_t time,
				std::shared_ptr<DocumentShard> shard = NULL, bool force_level = false,
				bool completed_sstable_compaction = false);

		std::shared_ptr<Options> options;
		std::unique_ptr<class DocumentCollectionManager> collection_manager;
		std::unique_ptr<MemoryManager> Memtable;
		std::unique_ptr<FileManager> Files;
		std::unique_ptr<FileReaderCache> ReaderCaches;

		// 获取当前读版本（用于 Debug / 测试）
		Version* GetReadVersion() const { return read_version.load(); }
		Version* GetCurrentVersion() const { return current_version; }

		// 线程安全地统计某 collection 当前在途（未落盘）pending shard 数量。
		// 在 version_mutex 保护下读取，避免与 CompactLoop 的 RemovePendingShard /
		// ProgressVersion 并发读写 pending_shards / current_version 造成数据竞争。
		size_t GetPendingShardCount(collection_id_t cid);
		// True when no compaction is queued or executing. Used by deterministic
		// benchmark/verification teardown before taking a read snapshot.
		bool CompactionsIdle();
		struct CompactionStats {
			uint64_t completed = 0;
			uint64_t flushes = 0;
			uint64_t output_bytes = 0;
			// Bytes written by flushes and by SSTable-to-SSTable compactions are
			// tracked separately so write amplification can be reported without
			// folding background work into the user payload denominator.
			uint64_t flush_output_bytes = 0;
			uint64_t compaction_input_bytes = 0;
			uint64_t compaction_output_bytes = 0;
			uint64_t user_payload_bytes = 0;
			uint64_t compute_ms = 0;
			uint64_t max_active = 0;
			std::vector<uint64_t> compute_samples_ms;
			std::vector<uint64_t> output_samples_bytes;
		};
		CompactionStats GetCompactionStats() const {
			std::lock_guard<std::mutex> lock(compaction_stats_mutex);
			return {compaction_completed.load(std::memory_order_relaxed),
				compaction_flushes.load(std::memory_order_relaxed),
				compaction_output_bytes.load(std::memory_order_relaxed),
				flush_output_bytes.load(std::memory_order_relaxed),
				compaction_input_bytes.load(std::memory_order_relaxed),
				compaction_sstable_output_bytes.load(std::memory_order_relaxed),
				user_payload_bytes.load(std::memory_order_relaxed),
				compaction_compute_ms.load(std::memory_order_relaxed),
				max_active_compactions.load(std::memory_order_relaxed),
				compaction_compute_samples_ms, compaction_output_samples_bytes};
		}
		// Record the exact bytes supplied by the benchmark as user-visible
		// insert/update payload.  This is intentionally explicit because the DB
		// core cannot infer JSON source bytes after parsing a DocumentEntry.
		void RecordUserPayloadBytes(uint64_t bytes) {
			user_payload_bytes.fetch_add(bytes, std::memory_order_relaxed);
		}
	private:
		std::atomic<time_t> epoch_id;
		ConcurrentList<time_t> write_epoch_table;
		std::mutex epoch_mutex;
		// P2-D: 升级为读写锁——纯读点（GetPendingShardForRead / GetPendingShardCount /
		// 只读 current_version）持 shared_lock 可并发，写点（AddDocumentShard /
		// RemovePendingShard / AppendVersion）持 unique_lock 独占，缓解读瓶颈。
		wp_shared_mutex version_mutex;
		std::atomic<Version *> read_version = NULL;
		Version * current_version = NULL;
		std::vector<std::shared_ptr<std::thread>> compact_thread;
		std::atomic<size_t> working_compact_thread = 0;
		// Compaction compute is deliberately allowed to overlap for disjoint
		// reserved inputs.  These counters are diagnostics for proving that the
		// expensive merge phase is not serialized by the publish mutex.
		std::atomic<size_t> active_compactions = 0;
		std::atomic<size_t> max_active_compactions = 0;
		std::atomic<uint64_t> compaction_sequence = 0;
		std::atomic<uint64_t> compaction_completed = 0;
		std::atomic<uint64_t> compaction_flushes = 0;
		std::atomic<uint64_t> compaction_output_bytes = 0;
		std::atomic<uint64_t> flush_output_bytes = 0;
		std::atomic<uint64_t> compaction_input_bytes = 0;
		std::atomic<uint64_t> compaction_sstable_output_bytes = 0;
		std::atomic<uint64_t> user_payload_bytes = 0;
			std::atomic<uint64_t> compaction_compute_ms = 0;
			// Protected by version_mutex. A single outstanding SSTable plan keeps
			// its receiving-level input set fresh; the next plan is selected from
			// the version published by the completed one. Flushes remain independent.
			bool sstable_compaction_outstanding = false;
		mutable std::mutex compaction_stats_mutex;
		std::vector<uint64_t> compaction_compute_samples_ms;
		std::vector<uint64_t> compaction_output_samples_bytes;
		std::atomic<bool> progressing_read_version = false;
		// 关闭标志：析构线程置真，compaction 线程在循环顶部与「在途归并内部」协作式检查，
		// 命中即尽快终止当前归并，避免大数据量下析构 join 被一次巨型归并长时间阻塞。
		std::atomic<bool> close{ false };

		// ==================== 写反压闸门（有界 pending 队列）====================
		// pending_flush_count：在途（已切出但尚未落盘）的 immutable shard 数量。
		//   - switch_active_shard_internal 中 AddDocumentShard 之后 +1；
		//   - CompactLoop 中 RemovePendingShard 之后 -1 并 notify。
		// 写线程在切换 active shard 之前，若该值 >= MEMTABLE_COUNT-1 就在
		// flush_gate_cv 上等待（用独立的 flush_gate_mutex，绝不持有
		// collection->mutex / version_mutex），从而把常驻内存限制在
		// 约 MEMTABLE_COUNT × MEMTABLE_SIZE，且不阻塞读 query。
		std::atomic<size_t> pending_flush_count{ 0 };
		std::mutex flush_gate_mutex;
		std::condition_variable flush_gate_cv;

		//compaction loop for background thread
		void CompactLoop();
		void ProgressReadVersion();
		time_t get_read_time();
		Version* get_read_version();
		
		friend class Transaction;
	friend class FileManager;
	friend class MemoryManager;
	};
}
