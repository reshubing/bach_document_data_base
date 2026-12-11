#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <shared_mutex>
#include <vector>
#include <utility>
#include "BLEND/utils/types.h"
#include "BLEND/file/FileWriter.h"
#include "DocumentCollectionManager.h"
#include "BLEND/sstable/Compaction.h"
#include "BLEND/sstable/Version.h"

namespace BLEND
{
	class DB;

	// 文档数据库内存管理器（双缓冲机制）
	class MemoryManager
	{
	public:
		MemoryManager() = delete;
		MemoryManager(const MemoryManager&) = delete;
		MemoryManager& operator=(const MemoryManager&) = delete;
		MemoryManager(DB* _db);
		~MemoryManager() = default;

		// 集合管理 - 使用 DB 的 collection_manager
		collection_id_t AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema);

		bool should_switch_shard(std::shared_ptr<DocumentShard> shard);
		void switch_active_shard(std::shared_ptr<DocumentCollection> collection);
		void switch_active_shard_internal(std::shared_ptr<DocumentCollection> collection, std::shared_ptr<DocumentShard> old_active);

		// 文档CRUD操作
		doc_id_t PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time);
		std::shared_ptr<document_t> GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t now_time);

		// 统一的文档读取方法：依次检查active shard -> pending_shards -> sstable文件
		std::shared_ptr<DocumentEntry> GetDocumentEntry(collection_id_t collection_id, doc_id_t doc_id, time_t read_time);
		void DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time);

		// flush相关
		void flush_shard_with_level0_merge(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id);

	private:
		// 单个memtable大小限制：128MB
		size_t single_memtable_limit;

		DB* db;

		// 从指定shard中获取文档的辅助函数
		std::shared_ptr<DocumentEntry> get_document_from_shard(
			std::shared_ptr<DocumentShard> shard, doc_id_t doc_id, time_t read_time);
	};
}