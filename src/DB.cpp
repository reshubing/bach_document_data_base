#include "BACH/db/DB.h"
#include "BACH/db/Transaction.h"

namespace BACH
{
	DB::DB(std::shared_ptr<Options> _options) :
		options(_options),
		epoch_id(1),
		write_epoch_table(_options->MAX_WORKER_THREAD)
	{
		if(options->MAX_FILE_READER_CACHE_SIZE != 0)
		{
			ReaderCaches = std::make_unique<FileReaderCache>(
				options->MAX_FILE_READER_CACHE_SIZE, options->STORAGE_DIR + "/");
		}
		else
		{
			struct rlimit rlim;
			if (getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
				perror("getrlimit failed");
				exit(-1);
			}
			rlim.rlim_cur = rlim.rlim_max;
			if (setrlimit(RLIMIT_NOFILE, &rlim) != 0) {
				perror("setrlimit failed");
				exit(-1);
			}
			ReaderCaches = std::make_unique<FileReaderCache>(0, options->STORAGE_DIR + "/");
		}
		Memtable = std::make_unique<MemoryManager>(this);
		Files = std::make_unique<FileManager>(this);
		DocumentCollectionManager = std::make_unique<DocumentCollectionManager>();
		for (idx_t i = 0; i < _options->NUM_OF_COMPACTION_THREAD; ++i)
		{
			compact_thread.push_back(std::make_shared<std::thread>(
				[&] {CompactLoop(); }));
			compact_thread[i]->detach();
		}
		read_version = current_version = new Version(this);	
	}
	DB::~DB()
	{
		close = true;
		Files->CompactionCV.notify_all();
		for(auto &i: compact_thread)
			if (i->joinable())
				i->join();
		read_version.load()->DecRef();
		current_version->DecRef();
		//std::cout << "closed" << std::endl;
	}
	Transaction DB::BeginTransaction()
	{
		time_t local_write_epoch_id = epoch_id.fetch_add(1, std::memory_order_relaxed);
		size_t pos = write_epoch_table.insert(local_write_epoch_id);
		time_t local_read_epoch_id;
		local_read_epoch_id = write_epoch_table.find_min() - 1;
		return Transaction(local_write_epoch_id, local_read_epoch_id, this,
			get_read_version(), pos);
	}
	Transaction DB::BeginReadOnlyTransaction()
	{
		time_t local_epoch_id = get_read_time();
		return Transaction(MAXTIME, local_epoch_id, this, get_read_version());
	}

	collection_id_t DB::AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema)
	{
		return DocumentCollectionManager->add_collection(collection_name, collection_schema);
	}

	void DB::UpdateCollection(const std::string& collection_name, const CollectionSchema& collection_schema)
	{
		DocumentCollectionManager->update_collection(collection_name, collection_schema);
	}

	std::shared_ptr<DocumentCollection> DB::GetCollectionByCollectionId(collection_id_t collection_id)
	{
		return DocumentCollectionManager->get_collection(collection_id);
	}

	std::shared_ptr<DocumentCollection> DB::GetCollectionByCollectionName(const std::string& collection_name)
	{
		return DocumentCollectionManager->get_collection(collection_name);
	}

	std::vector<std::shared_ptr<DocumentCollection>> DB::GetAllCollections()
	{
		return DocumentCollectionManager->get_all_collections();
	}

	void DB::CompactLoop()
	{
		while (true)
		{
			if (close)
				return;
			std::unique_lock <std::mutex> lock(Files->CompactionCVMutex);
			if (!Files->CompactionList.empty())
			{
				working_compact_thread.fetch_add(1, std::memory_order_relaxed);
				Compaction x(Files->CompactionList.front());
				Files->CompactionList.pop();
				lock.unlock();
				VersionEdit* edit;
				time_t time = 0;
				x.file_id = Files->GetFileID(x.label_id, x.target_level);
				if (x.Persistence != NULL)
				{
					// Flush shard to disk (memtable 直接与 Level 0 合并，严格 Leveling)
					edit = Memtable->flush_shard_with_level0_merge(x.Persistence, x.file_id);
					time = x.Persistence->max_time;
				}
				else
				{
					// SSTable compaction (严格 Leveling：两两合并)
					// merge_file_list 和 original_file_list 已经由 GetCompaction 填充
					x.time = current_version->epoch;
					time = x.time;
					edit = Files->MergeSSTable(x);
				}
				ProgressVersion(edit, time, x.Persistence, true);
				delete edit;
				working_compact_thread.fetch_add(-1, std::memory_order_relaxed);
				ProgressReadVersion();
			}
			else
			{
				Files->CompactionCV.wait_for(lock, std::chrono::milliseconds(200));
			}
		}
	}
	void DB::ProgressVersion(VersionEdit* edit, time_t time,
		std::shared_ptr<SizeEntry> size, bool force_leveling)
	{
		std::unique_lock<std::mutex> version_lock(version_mutex);
		Version* tmp = current_version;
		tmp->AddSizeEntry(size);
		current_version = new Version(tmp, edit, time);
		auto compact = current_version->GetCompaction(edit, force_leveling);
		if (compact != NULL)
		{
			Files->AddCompaction(*compact);
			delete compact;
		}
		version_lock.unlock();
	}
	void DB::ProgressReadVersion()
	{
		while (true)
		{
			time_t nrt = get_read_time();
			Version* tail = read_version.load();
			if (tail->next_epoch == (time_t)-1 || tail->next_epoch >= nrt)
				break;
			if (read_version.compare_exchange_weak(tail, tail->next))
			{
				tail->DecRef();
			}
		}
	}
	time_t DB::get_read_time()
	{
		if (write_epoch_table.empty())
			return epoch_id.load(std::memory_order_acquire);
		else
			return write_epoch_table.find_min() - 1;
	}
	Version* DB::get_read_version()
	{
		Version* version;
		while(true)
		{
			version = read_version.load();
			if(version->AddRef())
				return version;
		}
	}
}