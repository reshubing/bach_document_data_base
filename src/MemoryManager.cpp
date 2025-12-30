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
	sstable分为五个主要行
	（1）树状结构存储行：按 JSON 串主键有序存储其树状结构表示，将每个 JSON 串抽象为层级树模型，其中叶子节点对应具体字段，形成文档数据的逻辑组织框架。
	（2）字段元数据行：记录与 Compressed Sparse Row（CSR）格式对应的叶子节点字段信息，包括字段数据类型及存储位置 —— 其中存储位置信息直接指向第三行中对应字段的物理偏移，建立逻辑树结构与物理存储的映射关系。
	（3）列式数据存储行：按字段维度采用列式存储组织全量文档数据，将相同字段的数值集中存储，适配分析场景下的字段级批量查询需求，提升数据读取效率。
	（4）字段掩码行：维护各字段的掩码（mask）信息，用于加速查询过程中中间结果的高效传递与过滤，减少无效数据的内存加载与计算开销。
	（5）字段特征行：存储各字段的取值范围及特征属性，用于在查询阶段快速过滤无关数据，降低不必要的 IO 与计算开销，进一步优化分析查询的响应速度。
	1.遍历doc_id2pool_index，此时doc_id2pool_index是按照doc_id有序的，根据doc_id对应的pool_index，在doc_pool中找到对应的DocumentEntry，得到DocumentEntry的json_tree。
	2.遍历CollectionSchema的fields,得到vector<std::pair<std::string, std::string>>field_value_list,对于INT32等固定长度类型的，只使用pair中第二个string字段;同时也生成一个vector<std::string>field_mask_list来储存掩码。
	3.对json_tree执行sort_json_tree进行排序，然后对json_tree进行树形的遍历,找到所有叶子结点（json_tree[i].size() == 0），将叶子结点数据放置到相应的field_value_list的string对的第二个string中（STRING、ARRAY、TIMESTAMP、BINARY，利用两个string，一个string存offset，一个string存数据；INT64、INT32、DOUBLE、BOOL，只利用第二个string，直接存数据，例如INT66和DOUBLE就每64个char为一个数据,BOOL每1个char为一个数据），同时将json_field_pool中的begin设置为数据在field_value_list对应的string中的下标。
	4.计算掩码这块暂时todo(),每个字段的掩码个数根json_tree中的深度有关，深度为多少则掩码个数为多少，并对掩码行做一下索引
	5.字段特征行这块也是保留todo()
	6.将json_tree转为CSR格式存储为树状结构存储行，然后把CSR对应的TreePointEntry中的type和begin给同样生成为字段元数据行。
	7.通过以上逻辑，flush_shard进行落盘生成sstable，参考sstablebuilder实现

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