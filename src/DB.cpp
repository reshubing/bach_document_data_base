#include "BLEND/db/DB.h"
#include "BLEND/db/Transaction.h"
#include <chrono>    // 析构诊断计时
#include <iostream>  // 析构阶段诊断输出
#include <thread>    // std::this_thread::sleep_for
#include <unordered_set>

namespace BLEND
{
	DB::DB(std::shared_ptr<Options> _options) :
		options(_options),
		epoch_id(1),
		write_epoch_table(_options->MAX_WORKER_THREAD)
	{
		if(options->MAX_FILE_READER_CACHE_SIZE != 0)
		{
			ReaderCaches = std::make_unique<FileReaderCache>(
				options->MAX_FILE_READER_CACHE_SIZE, options->STORAGE_DIR + "/");
		}
		else
		{
			struct rlimit rlim;
			if (getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
				perror("getrlimit failed");
				exit(-1);
			}
			rlim.rlim_cur = rlim.rlim_max;
			if (setrlimit(RLIMIT_NOFILE, &rlim) != 0) {
				perror("setrlimit failed");
				exit(-1);
			}
			ReaderCaches = std::make_unique<FileReaderCache>(0, options->STORAGE_DIR + "/");
		}
		Memtable = std::make_unique<MemoryManager>(this);
		Files = std::make_unique<FileManager>(this);
		collection_manager = std::make_unique<class DocumentCollectionManager>();
		for (idx_t i = 0; i < _options->NUM_OF_COMPACTION_THREAD; ++i)
		{
			compact_thread.push_back(std::make_shared<std::thread>(
				[&] {CompactLoop(); }));
			// Do NOT detach - we need to join threads during shutdown
		}
		read_version = current_version = new Version(this);	
	}
	DB::~DB()
	{
		close = true;
		Files->CompactionCV.notify_all();
		// 唤醒可能卡在写反压闸门上的写线程，避免析构 join 前它们永久等待。
		flush_gate_cv.notify_all();
		for(auto &i: compact_thread)
			if (i->joinable())
				i->join();
		read_version.load()->DecRef();
		current_version->DecRef();
		//std::cout << "closed" << std::endl;
	}
	Transaction DB::BeginTransaction()
	{
		time_t local_write_epoch_id, local_read_epoch_id;
		size_t pos;
		{
			std::lock_guard<std::mutex> lock(epoch_mutex);
			local_write_epoch_id = epoch_id.fetch_add(1, std::memory_order_relaxed);
			pos = write_epoch_table.insert(local_write_epoch_id);
			local_read_epoch_id = write_epoch_table.find_min() - 1;
		}
		return Transaction(local_write_epoch_id, local_read_epoch_id, this,
			get_read_version(), pos);
	}
	size_t DB::GetPendingShardCount(collection_id_t cid)
	{
		std::shared_lock<wp_shared_mutex> version_lock(version_mutex);
		size_t cnt = 0;
		if (current_version) {
			for (auto& ps : current_version->GetPendingShards())
				if (ps.collection_id == cid) ++cnt;
		}
		return cnt;
	}

	bool DB::CompactionsIdle()
	{
		std::lock_guard<std::mutex> lock(Files->CompactionCVMutex);
		return Files->CompactionList.empty() && Files->ActiveCompactionRanges.empty() &&
			working_compact_thread.load(std::memory_order_relaxed) == 0;
	}
	Transaction DB::BeginReadOnlyTransaction()
	{
		time_t local_epoch_id = get_read_time();
		return Transaction(MAXTIME, local_epoch_id, this, get_read_version());
	}

	collection_id_t DB::AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema)
	{
		// 通过 MemoryManager 添加 collection，这样两者共享同一个 collection_manager
		return Memtable->AddCollection(collection_name, collection_schema);
	}

	void DB::UpdateCollection(const std::string& collection_name, const CollectionSchema& collection_schema)
	{
		collection_manager->update_collection(collection_name, collection_schema);
	}

	std::shared_ptr<DocumentCollection> DB::GetCollectionByCollectionId(collection_id_t collection_id)
	{
		return collection_manager->get_collection(collection_id);
	}

	std::shared_ptr<DocumentCollection> DB::GetCollectionByCollectionName(const std::string& collection_name)
	{
		return collection_manager->get_collection(collection_name);
	}

	std::vector<std::shared_ptr<DocumentCollection>> DB::GetAllCollections()
	{
		return collection_manager->get_all_collections();
	}

	void DB::CompactLoop()
	{
		while (true)
		{
			if (close)
				return;
			std::unique_lock <std::mutex> lock(Files->CompactionCVMutex);
			if (!Files->CompactionList.empty())
			{
				// Pick the first task whose document range does not overlap another
				// active task for the same collection. Adjacent-level compactions can
				// share an intermediate SSTable (one writes L1 while another consumes
				// L1), so target_level alone is not a sufficient conflict key.
				const size_t queued = Files->CompactionList.size();
				bool found_runnable = false;
				Compaction x;
				std::vector<Compaction> candidates;
				candidates.reserve(queued);
				for (size_t i = 0; i < queued; ++i) {
					candidates.emplace_back(std::move(Files->CompactionList.front()));
					Files->CompactionList.pop();
				}
				struct QueuedRange {
					collection_id_t collection_id;
					doc_id_t doc_id_b;
					doc_id_t doc_id_e;
				};
				std::vector<QueuedRange> earlier_ranges;
				earlier_ranges.reserve(candidates.size());
				size_t selected = candidates.size();
				for (size_t i = 0; i < candidates.size(); ++i) {
					auto& candidate = candidates[i];
					doc_id_t range_b = MAXDOCID;
					doc_id_t range_e = 0;
					if (candidate.Persistence != nullptr) {
						range_b = candidate.Persistence->doc_id_b;
						range_e = candidate.Persistence->doc_id_e;
					}
					for (auto* file : candidate.merge_file_list) {
						range_b = std::min(range_b, file->doc_id_b);
						range_e = std::max(range_e, file->doc_id_e);
					}
					for (auto* file : candidate.original_file_list) {
						range_b = std::min(range_b, file->doc_id_b);
						range_e = std::max(range_e, file->doc_id_e);
					}
					bool overlaps = false;
					for (const auto& earlier : earlier_ranges) {
						if (earlier.collection_id == candidate.label_id &&
						    range_b <= earlier.doc_id_e &&
						    range_e >= earlier.doc_id_b) {
							overlaps = true;
							break;
						}
					}
					// Record every earlier task, including a currently blocked one. A
					// later overlapping flush must not jump ahead merely because the
					// earlier task is waiting for an active range to drain.
					earlier_ranges.push_back({candidate.label_id, range_b, range_e});
					if (!overlaps) {
						for (const auto& active_range : Files->ActiveCompactionRanges) {
							if (active_range.collection_id == candidate.label_id &&
							    range_b <= active_range.doc_id_e &&
							    range_e >= active_range.doc_id_b) {
								overlaps = true;
								break;
							}
						}
					}
					if (overlaps) continue;

					candidate.execution_id = compaction_sequence.fetch_add(1, std::memory_order_relaxed);
					candidate.reserved_doc_id_b = range_b;
					candidate.reserved_doc_id_e = range_e;
					Files->ActiveCompactionRanges.push_back({
						candidate.execution_id, candidate.label_id, candidate.target_level,
						range_b, range_e});
					selected = i;
					found_runnable = true;
					break;
				}
				if (found_runnable)
					x = std::move(candidates[selected]);
				for (size_t i = 0; i < candidates.size(); ++i)
					if (i != selected) Files->CompactionList.push(std::move(candidates[i]));
				if (!found_runnable) {
					Files->CompactionCV.wait_for(lock, std::chrono::milliseconds(50));
					continue;
				}
				working_compact_thread.fetch_add(1, std::memory_order_relaxed);
				lock.unlock();
				// GetCompaction reserves its input files (file->merging=true) while
				// holding version_mutex.  The expensive tree/columnar merge therefore
				// does not need the global execution mutex and can overlap with other
				// compactions whose reserved ranges do not overlap.
				const uint64_t compaction_id = x.execution_id;
				auto release_range = [&]() {
					std::lock_guard<std::mutex> range_lock(Files->CompactionCVMutex);
					auto& ranges = Files->ActiveCompactionRanges;
					ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
						[&](const auto& range) { return range.execution_id == compaction_id; }),
						ranges.end());
					Files->CompactionCV.notify_all();
				};
				const size_t active = active_compactions.fetch_add(1, std::memory_order_acq_rel) + 1;
				size_t observed_max = max_active_compactions.load(std::memory_order_relaxed);
				while (active > observed_max &&
				       !max_active_compactions.compare_exchange_weak(
						   observed_max, active, std::memory_order_relaxed)) {}
				if (active > 1) {
					std::cerr << "[compaction] overlapping compute id=" << compaction_id
					          << " active=" << active
					          << " kind=" << (x.Persistence ? "flush" : "sstable")
					          << " target_level=" << x.target_level
					          << " range=[" << x.reserved_doc_id_b << ',' << x.reserved_doc_id_e << ']'
					          << std::endl;
				}
				const auto compute_begin = std::chrono::steady_clock::now();
				VersionEdit* edit = nullptr;
				time_t time = 0;
				auto shard_to_cleanup = x.Persistence;  // Save for cleanup
				// A flush discovers its overlapping L0 inputs inside
				// MergeMemtableWithLevel0(), after the scheduler has reserved only the
				// shard's original range. Keep selection, merge, and publication in one
				// serial critical section so another flush cannot select the same L0
				// file or publish a physically newer file for a logically older shard.
				// SSTable compactions may still compute concurrently; only their short
				// publication phase waits for this mutex.
				std::unique_lock<std::mutex> execution_lock(
					Files->CompactionExecutionMutex, std::defer_lock);
				if (x.Persistence != nullptr)
					execution_lock.lock();
				// Capture the physical input bytes before Merge* publishes a new
				// version.  A FileMetaData can occur in either list (or, for a
				// defensive future scheduler, both), so de-duplicate pointers.
				uint64_t input_bytes = 0;
				if (x.Persistence == nullptr) {
					std::unordered_set<const FileMetaData*> seen_inputs;
					auto add_input = [&](const std::vector<FileMetaData*>& files) {
						for (const auto* file : files) {
							if (file && seen_inputs.insert(file).second)
								input_bytes += static_cast<uint64_t>(file->file_size);
						}
					};
					add_input(x.merge_file_list);
					add_input(x.original_file_list);
				}
				if (x.Persistence != NULL)
				{
					// Flush shard to disk (memtable 直接与 Level 0 合并，严格 Leveling)
					edit = Files->MergeMemtableWithLevel0(x);
					time = x.Persistence->max_time;
				}
				else
				{
					// SSTable compaction (严格 Leveling：两两合并)
					// merge_file_list 和 original_file_list 已经由 GetCompaction 填充
					{
						std::shared_lock<wp_shared_mutex> version_lock(version_mutex);
						x.time = current_version->epoch;
					}
					time = x.time;
					edit = Files->MergeSSTable(x);
				}
				const auto compute_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - compute_begin).count();
				// edit == NULL 表示归并在关闭时被协作式中止（半成品文件已清理）：
				// 直接放弃本次 compaction，不推进版本，随后循环顶部的 close 检查会让线程退出。
				if (edit == NULL)
				{
					if (x.Persistence == nullptr) {
						std::unique_lock<wp_shared_mutex> version_lock(version_mutex);
						sstable_compaction_outstanding = false;
					}
					active_compactions.fetch_sub(1, std::memory_order_acq_rel);
					release_range();
					working_compact_thread.fetch_add(-1, std::memory_order_relaxed);
					return;
				}
				uint64_t output_bytes = 0;
				for (const auto& file : edit->EditFileList)
					if (!file.deletion) output_bytes += static_cast<uint64_t>(file.file_size);
				compaction_output_bytes.fetch_add(output_bytes, std::memory_order_relaxed);
				if (x.Persistence != nullptr) {
					flush_output_bytes.fetch_add(output_bytes, std::memory_order_relaxed);
				} else {
					compaction_input_bytes.fetch_add(input_bytes, std::memory_order_relaxed);
					compaction_sstable_output_bytes.fetch_add(output_bytes, std::memory_order_relaxed);
				}
				compaction_compute_ms.fetch_add(static_cast<uint64_t>(compute_ms), std::memory_order_relaxed);
				compaction_completed.fetch_add(1, std::memory_order_relaxed);
				{
					std::lock_guard<std::mutex> stats_lock(compaction_stats_mutex);
					compaction_compute_samples_ms.push_back(static_cast<uint64_t>(compute_ms));
					compaction_output_samples_bytes.push_back(output_bytes);
				}
				if (x.Persistence != nullptr)
					compaction_flushes.fetch_add(1, std::memory_order_relaxed);
				// Version construction and metadata/file cleanup remain serialized.
				// This is intentionally the short publication phase, after all tree
				// merging and SSTable writing has completed.
				const auto publish_begin = std::chrono::steady_clock::now();
				if (!execution_lock.owns_lock())
					execution_lock.lock();
				ProgressVersion(edit, time, x.Persistence, true,
					x.Persistence == nullptr);
				delete edit;

				if (shard_to_cleanup != nullptr) {
					pending_flush_count.fetch_sub(1, std::memory_order_relaxed);
					flush_gate_cv.notify_all();
				}
				const auto publish_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - publish_begin).count();
				if (active_compactions.load(std::memory_order_relaxed) > 1) {
					std::cerr << "[compaction] complete id=" << compaction_id
					          << " compute_ms=" << compute_ms
					          << " publish_ms=" << publish_ms
					          << " active=" << active_compactions.load(std::memory_order_relaxed)
					          << std::endl;
				}
				ProgressReadVersion();
				active_compactions.fetch_sub(1, std::memory_order_acq_rel);
				release_range();
				working_compact_thread.fetch_add(-1, std::memory_order_relaxed);
			}
			else
			{
				Files->CompactionCV.wait_for(lock, std::chrono::milliseconds(200));
			}
		}
	}
	void DB::ProgressVersion(VersionEdit* edit, time_t time,
		std::shared_ptr<DocumentShard> shard, bool force_leveling,
		bool completed_sstable_compaction)
	{
		std::unique_lock<wp_shared_mutex> version_lock(version_mutex);
		Version* tmp = current_version;

		current_version = new Version(tmp, edit, time);
		if (shard) current_version->RemovePendingShard(shard);
		tmp->DecRef();

		if (completed_sstable_compaction)
			sstable_compaction_outstanding = false;
		auto compact = sstable_compaction_outstanding
			? nullptr : current_version->GetCompaction(edit, force_leveling);
		if (compact != NULL)
		{
			sstable_compaction_outstanding = true;
			Files->AddCompaction(*compact);
			delete compact;
		}
		version_lock.unlock();
	}
	void DB::ProgressReadVersion()
	{
		std::unique_lock<wp_shared_mutex> lock(version_mutex);
		const time_t nrt = get_read_time();
		auto* tail = read_version.load();
		while (tail->next && tail->next_epoch <= nrt) {
			auto* next = tail->next;
			read_version.store(next);
			tail->DecRef();
			tail = next;
		}
	}
	time_t DB::get_read_time()
	{
		std::lock_guard<std::mutex> lock(epoch_mutex);
		const auto first_writer = write_epoch_table.find_min();
		return first_writer == std::numeric_limits<time_t>::max()
			? epoch_id.load(std::memory_order_relaxed) - 1 : first_writer - 1;
	}
	Version* DB::get_read_version()
	{
		std::shared_lock<wp_shared_mutex> lock(version_mutex);
		auto* version = read_version.load();
		version->AddRef();
		return version;
	}
}
