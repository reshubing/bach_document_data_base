#pragma once

#include <algorithm>
#include <list>
#include <vector>
#include "BACH/sstable/Compaction.h"

namespace BACH
{
	class DB;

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
		void AddDocumentShard(std::shared_ptr < DocumentShard > x);

		std::vector<          //collection_id
			std::vector<      //level
			std::vector<
			FileMetaData*>>> FileIndex;
		Version* next;
		time_t epoch;
		time_t next_epoch;

	private:
		std::vector<          //collection_id
			std::vector<      //level
			size_t>> FileTotalSize;
		std::atomic<idx_t> ref = 1;
		std::shared_ptr < DocumentShard > document_shard = NULL;
		DB* db;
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
		idx_t level = -1;
		idx_t idx = 0;
		size_t file_size, size;
		bool end = false;
		void nextlevel();
		bool findDocId();
	};
	bool FileCompareWithPair(FileMetaData* lhs, std::pair<doc_id_t, idx_t> rhs);
	bool FileCompare(FileMetaData* lhs, FileMetaData* rhs);
}