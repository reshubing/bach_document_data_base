#include "BACH/memory/MemoryManager.h"
#include "BACH/db/DB.h"
#include "BACH/file/FileWriter.h"
#include "BACH/sstable/DocumentSSTableBuilder.h"
#include "BACH/memory/DocumentCollectionManager.h"

namespace BACH
{
	MemoryManager::MemoryManager(DB* _db) : db(_db), total_memory_usage(0)
	{
		// 设置双缓冲内存限制
		single_memtable_limit = db->options->MEMTABLE_SIZE;  // 128MB
		total_memory_limit = db->options->TOTAL_MEMORY_LIMIT;  // 总内存限制,包括了所有的collection的内存花销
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

		// 检查active shard是否需要切换
		auto active_shard = collection->get_active_shard();
		if (should_switch_shard(active_shard))
		{
			// 切换到另一个shard
			switch_active_shard(collection);
			active_shard = collection->get_active_shard();
		}

		doc_id_t doc_id = collection->add_new_document(document, now_time);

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

		return collection->get_document_json(doc_id, now_time);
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

	bool MemoryManager::should_switch_shard(std::shared_ptr<DocumentShard> shard)
	{
		// 检查单个shard是否超过了128MB限制
		std::shared_lock<std::shared_mutex> lock(shard->mutex);
		return shard->memory_usage >= single_memtable_limit;
	}

	void MemoryManager::switch_active_shard(std::shared_ptr<DocumentCollection> collection)
	{
		std::unique_lock<std::shared_mutex> lock(collection->mutex);

		auto old_active = collection->get_active_shard();
		auto inactive = collection->get_inactive_shard();

		// 如果inactive shard还在flushing中，不能切换
		{
			std::shared_lock<std::shared_mutex> inactive_lock(inactive->mutex);
			if (!inactive->immutable && inactive->doc_id2pool_index->size() > 0)
			{
				// inactive shard还有数据且未完成flush，不能切换
				return;
			}
		}

		// 触发flush：将shard与Level 0中重叠的文件合并
		// 注意：immutable的标记由flush_shard_with_level0_merge内部处理
		flush_shard_with_level0_merge(old_active, collection->collection_id);

		// 切换active shard
		std::swap(collection->active_shards[0], collection->active_shards[1]);
	}

	void MemoryManager::check_memory_pressure()
	{
		size_t current_usage = total_memory_usage.load();

		// 如果总内存使用量超过了总限制，触发flush
		if (current_usage >= total_memory_limit)
		{
			auto collections = collection_manager.get_all_collections();
			for (const auto& collection : collections)
			{
				std::shared_lock<std::shared_mutex> collection_lock(collection->mutex);
				auto active_shard = collection->get_active_shard();

				// 检查active shard是否需要flush
				if (should_switch_shard(active_shard))
				{
					// 释放collection_lock以避免死锁
					collection_lock.unlock();
					switch_active_shard(collection);
				}
			}
		}
	}

	// void MemoryManager::create_flush_shard(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id)
	// {
	// 	Compaction compaction;
	// 	compaction.Persistence = shard;
	// 	compaction.label_id = collection_id;
	// 	compaction.target_level = 0;

	// 	// // 获取doc_id范围
	// 	// {
	// 	// 	std::shared_lock<std::shared_mutex> lock(shard->mutex);
	// 	// 	if (shard->doc_id2pool_index->empty())
	// 	// 	{
	// 	// 		return; // 空shard，不需要flush
	// 	// 	}
	// 	// 	compaction.doc_id_b = shard->doc_id2pool_index->begin()->first;
	// 	// 	compaction.doc_id_e = shard->doc_id2pool_index->rbegin()->first;
	// 	// 	compaction.doc_count = shard->doc_id2pool_index->size();
	// 	// }

	// 	db->Files->AddCompaction(compaction);
	// }

	// /*
	//  * Flush shard to disk (memtable -> sstable)
	//  * SSTable数据格式:
	//  *   part1: tree_structure (tree_csr, field_type, field_value_pos_in_columnar_data)
	//  *   part2: field_k_columnar_data, field_k_mask (include null mask)
	//  *   part3: (doc_id, doc_offset) list
	//  *   part4: (field_count, field_count_include_null, field_offset) list
	//  *   part5: part1, part2, part3, part4的offset + doc_count
	//  */
	// VersionEdit* MemoryManager::flush_shard(std::shared_ptr<DocumentShard> shard, idx_t file_id)
	// {
	// 	{
	// 		std::unique_lock<std::shared_mutex> lock(shard->mutex);
	// 		if (shard->immutable) {
	// 			return nullptr; // 已经被flush了
	// 		}

	// 		shard->immutable = true;
	// 	}

	// 	// 获取集合信息
	// 	auto collection = collection_manager.get_collection(shard->collection_id);
	// 	if (!collection) {
	// 		throw std::runtime_error("Collection not found: " + std::to_string(shard->collection_id));
	// 	}
	// 	if (!collection->schema) {
	// 		throw std::runtime_error("Collection schema not set for collection: " + std::to_string(shard->collection_id));
	// 	}

	// 	// 检查shard是否为空
	// 	{
	// 		std::shared_lock<std::shared_mutex> lock(shard->mutex);
	// 		if (shard->doc_id2pool_index->empty()) {
	// 			return nullptr; // 空shard，不需要flush
	// 		}
	// 	}

	// 	// 创建FileMetaData
	// 	doc_id_t min_doc_id, max_doc_id;
	// 	{
	// 		std::shared_lock<std::shared_mutex> lock(shard->mutex);
	// 		min_doc_id = shard->doc_id2pool_index->begin()->first;
	// 		max_doc_id = shard->doc_id2pool_index->rbegin()->first;
	// 	}

	// 	auto temp_file_metadata = new FileMetaData(shard->collection_id, 0, min_doc_id, file_id);
	// 	std::string file_path = db->options->STORAGE_DIR + "/" + temp_file_metadata->file_name;

	// 	auto schema = collection->schema;

	// 	// 创建文件写入器
	// 	auto file_writer = std::make_shared<FileWriter>(file_path);

	// 	// 创建DocumentSSTableBuilder
	// 	DocumentSSTableBuilder builder(file_writer, db->options);

	// 	// 设置集合schema
	// 	builder.setSchema(schema);

	// 	// 设置文档ID范围
	// 	builder.SetDocIdRange(min_doc_id, max_doc_id);

	// 	// 逐个添加文档
	// 	{
	// 		std::shared_lock<std::shared_mutex> lock(shard->mutex);
	// 		for (auto& doc_pair : *shard->doc_id2pool_index) {
	// 			doc_id_t doc_id = doc_pair.first;
	// 			idx_t pool_idx = doc_pair.second;
	// 			DocumentEntry& entry = shard->doc_pool[pool_idx];

	// 			// 对json_tree进行排序
	// 			entry.sort_json_tree();

	// 			builder.AddDocument(entry);
	// 		}
	// 	}

	// 	// 构建并写入SSTable
	// 	builder.buildAndWriteRows();

	// 	// 设置文件元数据
	// 	temp_file_metadata->filter = builder.GetSSTableDocBitmap();
	// 	temp_file_metadata->file_size = file_writer->file_size();
	// 	temp_file_metadata->doc_count = shard->doc_id2pool_index->size();
	// 	temp_file_metadata->doc_id_e = max_doc_id;

	// 	// 创建VersionEdit
	// 	VersionEdit* edit = new VersionEdit();
	// 	edit->EditFileList.push_back(std::move(*temp_file_metadata));

	// 	// 减少内存使用量
	// 	total_memory_usage -= shard->memory_usage;

	// 	return edit;
	// }

	// Level 0 有多个互相不重叠的 SSTable ：Memtable 落盘时直接与 Level 0 中与Memtable范围重叠的 SSTable 合并
	void MemoryManager::flush_shard_with_level0_merge(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id)
	{
		// 标记为不可变
		{
			std::unique_lock<std::shared_mutex> lock(shard->mutex);
			if (shard->immutable) {
				return; // 已经被flush了
			}
			shard->immutable = true;
		}

		// 获取集合信息
		auto collection = collection_manager.get_collection(shard->collection_id);
		if (!collection) {
			throw std::runtime_error("Collection not found: " + std::to_string(shard->collection_id));
		}
		if (!collection->schema) {
			throw std::runtime_error("Collection schema not set for collection: " + std::to_string(shard->collection_id));
		}

		// 检查shard是否为空
		{
			std::shared_lock<std::shared_mutex> lock(shard->mutex);
			if (shard->doc_id2pool_index->empty()) {
				total_memory_usage -= shard->memory_usage;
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
			std::shared_lock<std::shared_mutex> lock(shard->mutex);
			if (shard->doc_id2pool_index->empty()) {
				total_memory_usage -= shard->memory_usage;
				return;
			}
			compaction.doc_id_b = shard->doc_id2pool_index->begin()->first;
			compaction.doc_id_e = shard->doc_id2pool_index->rbegin()->first;
			compaction.doc_count = shard->doc_id2pool_index->size();
		}

		compaction.time = shard->max_time;

		// 查找 Level 0 中与 Shard 范围重叠的所有 SSTable
		{
			std::unique_lock<std::mutex> versionlock(db->version_mutex);
			auto& current_version = db->current_version;

			if (current_version->FileIndex.size() > shard->collection_id &&
				current_version->FileIndex[shard->collection_id].size() > 0)
			{
				auto& level0_files = current_version->FileIndex[shard->collection_id][0];

				// 遍历所有 Level 0 文件，找出所有与 Shard 范围重叠的文件
				for (auto& file : level0_files) {
					// 检查是否重叠：[file->doc_id_b, file->doc_id_e] 与 [compaction.doc_id_b, compaction.doc_id_e] 有交集
					// 且文件未被标记为 merging
					if (!file->merging &&
					    file->doc_id_b <= compaction.doc_id_e && file->doc_id_e >= compaction.doc_id_b) {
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