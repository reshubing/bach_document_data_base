#pragma once

#include <set>
#include <sys/resource.h>
#include "BACH/file/FileReaderCache.h"
#include "BACH/label/LabelManager.h"
#include "BACH/memory/MemoryManager.h"
#include "BACH/sstable/FileManager.h"
#include "BACH/sstable/Version.h"
#include "BACH/utils/ConcurrentList.h"

namespace BACH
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
		std::vector<std::shared_ptr<DocumentCollection>> GetAllCollectionLabels();
		//compact all documents in the collection
		void CompactAll(double_t ratio = 0.0);
		void ProgressVersion(VersionEdit* edit, time_t time,
			std::shared_ptr<SizeEntry> size = NULL, bool force_level = false);

		//void Persistence(std::string_view label, vertex_t merge_id);
		//void TestMerge(Compaction& x, idx_t type);

		std::shared_ptr<Options> options;
		std::unique_ptr<DocumentCollectionManager> DocCollectionManager;
		std::unique_ptr<MemoryManager> Memtable;
		std::unique_ptr<FileManager> Files;
		std::unique_ptr<FileReaderCache> ReaderCaches;
	private:
		std::atomic<time_t> epoch_id;
		ConcurrentList<time_t> write_epoch_table;
		std::mutex version_mutex;
		std::atomic<Version *> read_version = NULL;
		Version * current_version = NULL;
		std::vector<std::shared_ptr<std::thread>> compact_thread;
		std::atomic<size_t> working_compact_thread = 0;
		std::atomic<bool> progressing_read_version = false;
		bool close = false;
		//compaction loop for background thread
		void CompactLoop();
		void ProgressReadVersion();
		time_t get_read_time();
		Version* get_read_version();
		
		friend class Transaction;
	};
}