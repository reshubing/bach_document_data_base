#pragma once

#include <algorithm>
#include <list>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include "BLEND/sstable/Compaction.h"

namespace BLEND
{
	class DB;
	class DocumentEntry;
	struct CollectionQueryLayout;

	// Pending shard信息，用于MVCC读取
	struct PendingShardInfo
	{
		std::shared_ptr<DocumentShard> shard;
		time_t time_begin;  // shard中最早的文档时间戳
		time_t time_end;    // shard中最晚的文档时间戳（max_time）
		collection_id_t collection_id;

		PendingShardInfo(std::shared_ptr<DocumentShard> s, time_t begin, time_t end, collection_id_t cid)
			: shard(s), time_begin(begin), time_end(end), collection_id(cid) {}
	};

	struct VersionEdit
	{
		std::vector<FileMetaData> EditFileList;
	};

	class Version
	{
	public:
		Version(DB* _db);
		Version(Version* _prev, VersionEdit* edit, time_t time);
		~Version();

		Compaction* GetCompaction(VersionEdit* edit, bool force_level = false);

		bool AddRef();
		void DecRef();

		// 添加shard到pending列表（带时间戳信息）
		void AddDocumentShard(std::shared_ptr<DocumentShard> shard, time_t time_begin, time_t time_end, collection_id_t collection_id);

		// 获取指定collection和时间戳的pending shard（用于MVCC读取）
		std::shared_ptr<DocumentShard> GetPendingShardForRead(collection_id_t collection_id, time_t read_time) const;

		// 获取所有pending shards（用于遍历）
		// 返回拷贝而非引用：调用侧须在持 shared_lock(version_mutex) 时调用，
		// 避免与 AddDocumentShard/RemovePendingShard 的 emplace_back/erase 并发
		// 导致 vector 扩容时迭代器悬垂（data race → shared_mutex 状态损坏 → 死锁）。
		std::vector<PendingShardInfo> GetPendingShards() const { return pending_shards; }

		// 移除已落盘的shard
		void RemovePendingShard(std::shared_ptr<DocumentShard> shard);

		// 移除过期的 pending shards（读时间戳大于 shard 的 max_time 后可以安全移除)
		void RemoveExpiredPendingShards(time_t safe_read_time);

		std::vector<std::vector<std::vector<FileMetaData*>>> FileIndex;
		std::vector<std::vector<size_t>> FileTotalSize;
		Version* next;
		time_t epoch, next_epoch;
		DB* db;
		mutable std::mutex query_layout_mutex;
		std::unordered_map<collection_id_t, std::shared_ptr<CollectionQueryLayout>> query_layouts;

	private:
		std::vector<PendingShardInfo> pending_shards;  // 满了后移交给Version的shard列表（带时间戳）
		std::atomic<idx_t> ref;
		friend class VersionIterator;
	};

	class VersionIterator
	{
	public:
		VersionIterator(Version* _version, collection_id_t _collection_id, doc_id_t _doc_id);
		~VersionIterator() = default;
		FileMetaData* GetFile() const;
		bool End() const { return end; }
		void next();
	private:
		Version* version;
		collection_id_t collection_id;
		doc_id_t doc_id;
		idx_t level = 0;
		std::vector<FileMetaData*> covering_files;  // 当前层覆盖 doc_id 的文件，按 file_id 降序（新→旧）
		size_t pos = 0;                             // covering_files 中的当前位置
		bool end = false;
		// 从当前 level 起逐层查找第一个含覆盖 doc_id 文件的层，填充 covering_files。
		// 不再依赖 doc_id 桶对齐，而是基于 [doc_id_b, doc_id_e] 范围覆盖定位。
		void advanceToNextCoveringLevel();
	};

	bool FileCompareWithPair(FileMetaData* lhs, std::pair<doc_id_t, idx_t> rhs);
	bool FileCompare(FileMetaData* lhs, FileMetaData* rhs);
}
