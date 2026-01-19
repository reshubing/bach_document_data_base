#include "BACH/memory/MemoryManager.h"
#include "BACH/db/DB.h"
#include "BACH/file/FileWriter.h"
#include "BACH/sstable/DocumentSSTableBuilder.h"
#include "BACH/memory/DocumentCollectionManager.h"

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

			create_flush_shard(shard_info.second, shard_info.second->collection_id);
			
		}
	}

	void create_flush_shard(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id) {
		Compaction compaction;
		compaction.Persistence = shard;
		compaction.label_id = collection_id;
		compaction.target_level = 0;
		compaction.doc_id_b = shard->doc_id2pool_index->begin()->first;
		compaction.doc_id_e = shard->doc_id2pool_index->rbegin()->first;
		compaction.doc_count = shard->doc_id2pool_index->size();
		db->Files->AddCompaction(compaction);
	}

	/*	
	实现flush落盘生成sstable的逻辑 (现在sstable结构变了，这个还没更新)
	sstable数据格式
		part1: tree_structure, （tree_csr,field_type,field_value_pos_in_columnar_data）三元组形式的list  对doc的json树结构进行行存
		part2: field_k_columnar_data, field_k_mask     对json的每个字段的数据和掩码进行列存
		part3: (doc_id, doc_offset)  list，存储当前sstable每个doc的id和其在part1中的位置 
		part4: (field_count, field_count_include_null, field_offset)  list，存储当前sstable每个字段的个数和其在part2中的位置
		part5: part1, part2, part3, part4的offset + doc_count
	1. 遍历每个DocumentEntry，构建tree_structure部分，同时计算出每个字段与其他字段的lca，存放在mask_list中
	2. 把树结构信息和列存属性进行落盘，同时根据是否为null值构建出null_mask，根据mask_list构建出每层的mask然后落盘
	*/
	VersionEdit* MemoryManager::flush_shard(std::shared_ptr<DocumentShard> shard, idx_t file_id)
	{
		{
			std::unique_lock<std::shared_mutex> lock(shard->mutex);
			if (shard->immutable) {
				return; // 已经被flush了
			}

			shard->immutable = true;
		}

		auto temp_file_metadata = new FileMetaData(shard->collection_id, 0, shard->doc_id2pool_index->begin()->first, file_id);
		// 生成SSTable文件路径
		std::string file_path = temp_file_metadata->file_name;

		// 获取集合信息
		auto collection = collection_manager.get_collection(shard->collection_id);
		if (!collection) {
			throw std::runtime_error("Collection not found: " + std::to_string(shard->collection_id));
		}
		if (!collection->schema) {
			throw std::runtime_error("Collection schema not set for collection: " + std::to_string(shard->collection_id));
		}

		auto schema = collection->schema;

		// 创建文件写入器
		auto file_writer = std::make_shared<FileWriter>(file_path);

		// 创建DocumentSSTableBuilder
		DocumentSSTableBuilder builder(file_writer, db->options);

		// 设置集合schema
		builder.SetSchema(schema);

		// 设置文档ID范围（doc_id2pool_index已排序，直接取首尾）
		if (shard->doc_id2pool_index->empty()) {
			throw std::runtime_error("Shard has no documents to flush");
		}

		auto& first_pair = *shard->doc_id2pool_index->begin();
		auto& last_pair = *shard->doc_id2pool_index->rbegin();

		doc_id_t min_doc_id = first_pair.first;
		doc_id_t max_doc_id = last_pair.first;

		builder.SetDocIdRange(min_doc_id, max_doc_id);

		// 逐个添加文档
		for (auto& doc_pair : *shard->doc_id2pool_index) {
			doc_id_t doc_id = doc_pair.first;
			idx_t pool_idx = doc_pair.second;
			DocumentEntry& entry = shard->doc_pool[pool_idx];

			// 对json_tree进行排序
			entry.sort_json_tree();

			builder.AddDocument(entry);
		}

		builder.buildAndWriteRows();

		temp_file_metadata->filter = builder.GetSSTableDocBitmap();
		
	}
}