#include "BACH/memory/MemoryManager.h"
#include "BACH/db/DB.h"

namespace BACH
{
	MemoryManager::MemoryManager(DB* _db) : db(_db), total_memory_usage(0)
	{
		// 设置内存限制 (例如设置为MEM_TABLE_MAX_SIZE的2倍)
		memory_limit = db->options->MEM_TABLE_MAX_SIZE * 2;
	}

	collection_id_t MemoryManager::AddCollection(const std::string& collection_name)
	{
		return collection_manager.add_collection(collection_name);
	}

	doc_id_t MemoryManager::PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time)
	{
		auto collection = collection_manager.get_collection(collection_id);
		if (!collection) {
			return 0; // 集合不存在
		}

		doc_id_t doc_id = collection->put_document(document, now_time);

		// 更新内存使用量
		total_memory_usage += document.size() + sizeof(DocumentEntry);

		// 检查内存压力
		check_memory_pressure();

		return doc_id;
	}

	std::shared_ptr<document_t> MemoryManager::GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t now_time)
	{
		auto collection = collection_manager.get_collection(collection_id);
		if (!collection) {
			return nullptr;
		}

		return collection->get_document(doc_id, now_time);
	}

	void MemoryManager::DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time)
	{
		auto collection = collection_manager.get_collection(collection_id);
		if (!collection) {
			return;
		}

		collection->delete_document(primary_key, now_time);

		// 更新内存使用量
		total_memory_usage += sizeof(DocumentEntry);

		check_memory_pressure();
	}

	void MemoryManager::check_memory_pressure()
	{
		size_t current_usage = total_memory_usage.load();
		size_t memory_threshold_80 = memory_limit * 80 / 100;

		if (current_usage >= memory_threshold_80) {
			// 触发flush，将内存使用率降到30%
			flush_largest_shards(30);
		}
	}

	void MemoryManager::flush_largest_shards(size_t target_memory_ratio)
	{
		size_t target_memory = memory_limit * target_memory_ratio / 100;

		// 收集所有分片及其内存使用情况
		std::vector<std::pair<size_t, std::shared_ptr<DocumentShard>>> shard_list;

		auto collections = collection_manager.get_all_collections();
		for (const auto& collection : collections) {
			std::shared_lock<std::shared_mutex> collection_lock(collection->mutex);

			for (const auto& shard_pair : collection->active_shards) {
				const auto& shard = shard_pair.second;
				std::shared_lock<std::shared_mutex> shard_lock(shard->mutex);

				if (!shard->immutable && shard->memory_usage > 0) {
					shard_list.emplace_back(shard->memory_usage, shard);
				}
			}
		}

		// 按内存使用量降序排序
		std::sort(shard_list.rbegin(), shard_list.rend());

		// 从大到小flush分片，直到达到目标内存使用率
		for (const auto& shard_info : shard_list) {
			if (total_memory_usage.load() <= target_memory) {
				break;
			}

			flush_shard(shard_info.second);
		}
	}

	void MemoryManager::flush_shard(std::shared_ptr<DocumentShard> shard)
	{
		{
			std::unique_lock<std::shared_mutex> lock(shard->mutex);
			if (shard->immutable) {
				return; // 已经被flush了
			}

			shard->immutable = true;
		}

		// TODO: 实现flush到SSTable的逻辑
		// 1. 创建SSTableBuilder
		// 2. 遍历shard->doc_pool，将文档写入SSTable
		// 3. 生成索引信息
		// 4. 提交VersionEdit
		// 5. 清理分片内存
		

		// 临时实现：模拟flush过程
		size_t flushed_memory = shard->memory_usage;
		shard->doc_pool.clear();
		shard->doc_id2pool_index.reset();
		shard->field_indexes.clear();
		shard->memory_usage = 0;

		// 更新总内存使用量
		total_memory_usage -= flushed_memory;
	}
}