#include "BLEND/memory/MemoryManager.h"
#include "BLEND/db/DB.h"
#include "BLEND/file/FileWriter.h"
#include "BLEND/sstable/DocumentSSTableBuilder.h"
#include "BLEND/memory/DocumentCollectionManager.h"

namespace BLEND
{
	MemoryManager::MemoryManager(DB* _db) : db(_db)
	{
		// 设置内存限制
		single_memtable_limit = db->options->MEMTABLE_SIZE;  // 128MB
	}

	collection_id_t MemoryManager::AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema)
	{
		return db->collection_manager->add_collection(collection_name, collection_schema);
	}

	doc_id_t MemoryManager::PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time)
	{
		auto collection = db->collection_manager->get_collection(collection_id);
		if (!collection) {
			return 0; // 集合不存在
		}

		// Retry loop for shard switching
		while (true) {
			// 内存检查：active_shard 是 atomic<shared_ptr>，不需要 collection->mutex。
			// 此前持 rdlock(collection->mutex) 再 rdlock(shard->mutex) 会在
			// add_document 的 pending wrlock(shard->mutex) 时被阻塞，导致
			// flush coordinator 的 wrlock(collection->mutex) 也被阻塞 → 死锁。
			bool needs_switch = false;
			{
				auto active_shard = collection->get_active_shard();
				std::shared_lock<wp_shared_mutex> shard_lock(active_shard->mutex);
				if (active_shard->immutable) {
					continue;
				}
				if (active_shard->memory_usage >= single_memtable_limit) {
					needs_switch = true;
				}
			}

			if (!needs_switch) {
				// add_new_document → add_document 内部用 retry 处理 immutable，
				// 不需要 collection->mutex，避免 collection→shard 嵌套锁 convoy 死锁。
				doc_id_t doc_id = collection->add_new_document(document, now_time);
				return doc_id;
			}

			// ==================== 写反压 ====================
			// active shard 已满、准备切换。此时若在途未落盘的 immutable shard 数
			// 已达上限（MEMTABLE_COUNT-1），先阻塞等待后台 flush 把队列降下来，
			// 再去切换。等待只用独立的 flush_gate_mutex，绝不持有
			// collection->mutex / version_mutex，因此读 query 完全不受影响；
			// 这条待插入的 document 此刻尚未写入，等待结束后才写，数据不丢不半。
			{
				size_t limit = db->options->MEMTABLE_COUNT > 1
					? db->options->MEMTABLE_COUNT - 1 : 1;  // 至少允许 1 个在途，避免死锁
				std::unique_lock<std::mutex> gate(db->flush_gate_mutex);
				db->flush_gate_cv.wait(gate, [&] {
					return db->close.load(std::memory_order_relaxed) ||
						db->pending_flush_count.load(std::memory_order_relaxed) < limit;
				});
			}

		// Need to switch shard - acquire exclusive lock
		{
			std::unique_lock<wp_shared_mutex> collection_lock(collection->mutex);

			// Double-check: shard might have been switched by another thread
			auto active_shard = collection->get_active_shard();
			bool still_needs_switch;
			{
				std::shared_lock<wp_shared_mutex> shard_lock(active_shard->mutex);
				if (active_shard->immutable) {
					// Already switched, retry with new active shard
					continue;
				}
				still_needs_switch = (active_shard->memory_usage >= single_memtable_limit);
			}
			// 注意：shard_lock(R) 必须在此释放！此前在持 R 锁期间调用 add_new_document
			// → add_document(unique_lock 取 W)，对同一 shard->mutex 形成 R→W 自死锁
			// （std::shared_mutex / wp_shared_mutex 均不支持锁升级），写者优先下更会
			// 令 waiting_writers_>0 恒真，把所有 querier 一起冻死。

			if (!still_needs_switch) {
				// 另一线程已切换 shard（不再满）。释放 collection->mutex 后走正常写入路径；
				// add_document 内部的 retry 循环会处理此后的 shard 切换竞态，安全。
				collection_lock.unlock();
				doc_id_t doc_id = collection->add_new_document(document, now_time);
				return doc_id;
			}

			// We need to switch the shard
			switch_active_shard_internal(collection, active_shard);
		}
		// Loop back to retry with new shard
		}
	}

	std::shared_ptr<document_t> MemoryManager::GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t read_time)
	{
		auto collection = db->collection_manager->get_collection(collection_id);
		if (!collection) {
			return nullptr;
		}

		// 1. 首先从活跃shard中查找
		auto active_shard = collection->get_active_shard();
		if (active_shard) {
			auto doc = get_document_from_shard(active_shard, doc_id, read_time);
			if (doc && !doc->deleted) {
				return std::make_shared<document_t>(doc->materialized_content());
			}
		}

		// 2. 从pending_shards中查找（MVCC）
		{
			// P2-D: GetPendingShardForRead 为纯只读，持共享锁允许并发读者并行。
			std::shared_lock<wp_shared_mutex> lock(db->version_mutex);
			auto pending_shard = db->current_version->GetPendingShardForRead(collection_id, read_time);
			if (pending_shard) {
				auto doc = get_document_from_shard(pending_shard, doc_id, read_time);
				if (doc && !doc->deleted) {
                    return std::make_shared<document_t>(doc->materialized_content());
                }
            }
        }

		// 3. 从sstable文件中查找（通过VersionIterator）
		// TODO: 实现从FileIndex中查找的逻辑

		return nullptr; // 暂时返回nullptr
	}

	std::shared_ptr<DocumentEntry> MemoryManager::GetDocumentEntry(collection_id_t collection_id, doc_id_t doc_id, time_t read_time)
	{
		auto collection = db->collection_manager->get_collection(collection_id);
		if (!collection) {
			return nullptr;
		}

		// 1. 首先从活跃shard中查找
		auto active_shard = collection->get_active_shard();
		if (active_shard) {
			auto doc = get_document_from_shard(active_shard, doc_id, read_time);
			if (doc) {
               	return doc;
            }
		}

		// 2. 从pending_shards中查找（MVCC）
		{
			std::shared_lock<wp_shared_mutex> lock(db->version_mutex);
			auto pending_shard = db->current_version->GetPendingShardForRead(collection_id, read_time);
			if (pending_shard) {
				auto doc = get_document_from_shard(pending_shard, doc_id, read_time);
				if (doc) {
                    return doc;
                }
            }
        }

		// 3. 从sstable文件中查找（通过VersionIterator）
		// TODO: 实现从FileIndex中查找的逻辑

		return nullptr; // 暂时返回nullptr
	}

	// 从指定shard中获取文档的辅助函数
	std::shared_ptr<DocumentEntry> MemoryManager::get_document_from_shard(
		std::shared_ptr<DocumentShard> shard, doc_id_t doc_id, time_t read_time)
	{
		if (!shard) {
			return nullptr;
		}

		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		SkipListType::Accessor accessor(shard->doc_id2pool_index);

		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it == accessor.end()) {
			return nullptr;
		}

		idx_t current_index = it->second;

		// Hold shard mutex while accessing doc_pool
		std::shared_lock<wp_shared_mutex> lock(shard->mutex);

		// Validate index is within bounds
		if (current_index >= shard->doc_pool.size()) {
			return nullptr;
		}

		// 遍历版本链找到合适的版本
		while (current_index != NONEINDEX) {
			const DocumentEntry& entry = shard->doc_pool[current_index];
			if (entry.timestamp <= read_time) {
				return std::make_shared<DocumentEntry>(entry);
			}
			current_index = entry.prev_version;
		}

		return nullptr;
	}

	void MemoryManager::DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time)
	{
		auto collection = db->collection_manager->get_collection(collection_id);
		if (!collection) {
			return;
		}

		collection->delete_document(primary_key, now_time);
	}

	bool MemoryManager::should_switch_shard(std::shared_ptr<DocumentShard> shard)
	{
		// 检查单个shard是否超过了128MB限制
		std::shared_lock<wp_shared_mutex> lock(shard->mutex);
		return shard->memory_usage >= single_memtable_limit;
	}

	// Internal version that assumes caller holds collection->mutex
	void MemoryManager::switch_active_shard_internal(std::shared_ptr<DocumentCollection> collection, std::shared_ptr<DocumentShard> old_active)
	{
		// Mark the old shard as immutable BEFORE adding to Version
		// This ensures no more documents can be added
		bool has_documents = false;
		{
			std::unique_lock<wp_shared_mutex> shard_lock(old_active->mutex);
			if (old_active->immutable) {
				return;  // Already switched by another thread
			}
			old_active->immutable = true;
			has_documents = !old_active->doc_id2pool_index->empty();
			std::cout << "[DEBUG] Shard " << old_active.get() << " marked immutable with "
			          << old_active->doc_pool.size() << " documents" << std::endl;
		}

		// 获取shard的时间范围
		time_t time_begin = old_active->min_time;
		time_t time_end = old_active->max_time;

		auto new_shard = std::make_shared<DocumentShard>(collection->collection_id, 0);
		{
			std::unique_lock<wp_shared_mutex> version_lock(db->version_mutex);
			if (has_documents) {
				db->current_version->AddDocumentShard(old_active, time_begin, time_end, collection->collection_id);
				db->pending_flush_count.fetch_add(1, std::memory_order_relaxed);
			}
			collection->active_shard.store(new_shard, std::memory_order_release);
		}
		std::cout << "[DEBUG] Switched to new shard " << new_shard.get() << std::endl;

		if (has_documents) {
			// Note: We don't trigger flush here because caller needs to release lock first
			// The flush will be triggered by the background CompactLoop
			Compaction compaction;
			compaction.label_id = collection->collection_id;
			compaction.Persistence = old_active;
			compaction.target_level = 0;            // flush 落到 Level 0
			compaction.time = old_active->max_time; // 该 shard 的最大时间戳

			// 重叠 L0 文件必须在 compaction 真正执行时从 current_version 选择；
			// 在这里预选会让排队中的并发 flush 使用过期文件集，破坏严格 leveling。
			db->Files->AddCompaction(compaction);
		}
	}

	void MemoryManager::switch_active_shard(std::shared_ptr<DocumentCollection> collection)
	{
		std::unique_lock<wp_shared_mutex> lock(collection->mutex);

		auto old_active = collection->get_active_shard();

		// 复用 internal 实现：标记 immutable、移交 Version、创建新 active shard 并
		// 直接 AddCompaction（与 PutDocument 自动 flush 路径一致）。
		// 注意：不要再调用 flush_shard_with_level0_merge —— 该函数在 shard 已被
		// 标记 immutable 时会提前 return，导致 compaction 永不入队、数据卡在
		// pending_shards 无法落盘。
		switch_active_shard_internal(collection, old_active);
	}


	// Level 0 有多个互相不重叠的 SSTable ：Memtable 落盘时直接与 Level 0 中与Memtable范围重叠的 SSTable 合并
	void MemoryManager::flush_shard_with_level0_merge(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id)
	{
		// 标记为不可变
		{
			std::unique_lock<wp_shared_mutex> lock(shard->mutex);
			if (shard->immutable) {
				return; // 已经被flush了
			}
			shard->immutable = true;
		}

		// 获取集合信息
		auto collection = db->collection_manager->get_collection(shard->collection_id);
		if (!collection) {
			throw std::runtime_error("Collection not found: " + std::to_string(shard->collection_id));
		}
		if (!collection->schema) {
			throw std::runtime_error("Collection schema not set for collection: " + std::to_string(shard->collection_id));
		}

		// 检查shard是否为空
		{
			std::shared_lock<wp_shared_mutex> lock(shard->mutex);
			if (shard->doc_id2pool_index->empty()) {
				return; // 空shard，不需要flush
			}
		}

		// 创建Compaction对象并填充
		Compaction compaction;
		compaction.Persistence = shard;
		compaction.label_id = shard->collection_id;
		compaction.target_level = 0;

		// 获取 Shard 的 doc_id 范围和文档数量
		{
			std::shared_lock<wp_shared_mutex> lock(shard->mutex);
			if (shard->doc_id2pool_index->empty()) {
				return;
			}
		}

		compaction.time = shard->max_time;

		// 查找 Level 0 中与 Shard 范围重叠的所有 SSTable
		{
			std::unique_lock<wp_shared_mutex> versionlock(db->version_mutex);
			auto& current_version = db->current_version;

			if (current_version->FileIndex.size() > shard->collection_id &&
				current_version->FileIndex[shard->collection_id].size() > 0)
			{
				auto& level0_files = current_version->FileIndex[shard->collection_id][0];

				// 遍历所有 Level 0 文件，找出所有与 Shard 范围重叠的文件
				for (auto& file : level0_files) {
					// 检查是否重叠：[file->doc_id_b, file->doc_id_e] 与 [compaction.Persistence->doc_id_b, compaction.Persistence->doc_id_e] 有交集
					// 且文件未被标记为 merging
					if (!file->merging &&
					    file->doc_id_b <= compaction.Persistence->doc_id_e &&
					    file->doc_id_e >= compaction.Persistence->doc_id_b) {
						file->merging = true;
						compaction.original_file_list.push_back(file);
					}
				}
			}
		}

		// 将Compaction添加到队列，由CompactLoop异步处理
		db->Files->AddCompaction(compaction);
	}
}
