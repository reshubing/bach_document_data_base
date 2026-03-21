#pragma once

#include <set>
#include <sys/resource.h>
#include "BACH/file/FileReaderCache.h"
#include "BACH/memory/DocumentCollectionManager.h"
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
		std::vector<std::shared_ptr<DocumentCollection>> GetAllCollections();
		void FlushCollection(collection_id_t collection_id);
		void WaitForBackgroundCompactions();
		void DebugPrintCollectionFiles(collection_id_t collection_id);
		void ProgressVersion(VersionEdit* edit, time_t time,
			std::shared_ptr<DocumentShard> shard = NULL, bool force_level = false);

		std::shared_ptr<Options> options;
		std::unique_ptr<class DocumentCollectionManager> collection_manager;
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
			bool preserve_current_version_on_close = true;
			//compaction loop for background thread
		void CompactLoop();
		void ProgressReadVersion();
		time_t get_read_time();
		Version* get_read_version();
		
		friend class Transaction;
	friend class FileManager;
	friend class MemoryManager;
	};
}
