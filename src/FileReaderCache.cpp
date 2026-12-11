#include "BLEND/file/FileReaderCache.h"
#include "BLEND/sstable/FileMetaData.h"

namespace BLEND
{
	FileReaderCache::FileReaderCache(idx_t _max_size, std::string _prefix) :
		cache(_max_size, NULL), cache_deleting(_max_size),
		max_size(_max_size), prefix(_prefix), no_cache(_max_size == 0) {}
		
	FileReader* FileReaderCache::find(FileMetaData* file_data)
	{
		if (file_data == nullptr) return nullptr;
		for (;;) {
			std::unique_lock<std::mutex> lock(mutex);
			FileReader* x = file_data->reader.load(std::memory_order_acquire);
			// A different caller is constructing this reader.  Do not hold the
			// cache lock while waiting, otherwise that caller could not publish it.
			if (x == (FileReader*)-1) {
				lock.unlock();
				std::this_thread::yield();
				continue;
			}
			if (x == nullptr) {
				// The cache lock makes the sentinel publication and slot update
				// mutually exclusive with eviction/deletecache.  Keep the sentinel
				// for compatibility with Version/FileReaderCache teardown paths.
				file_data->reader.store((FileReader*)-1, std::memory_order_release);
				x = new FileReader(prefix + file_data->file_name, file_data->id);
				file_data->reader.store(x, std::memory_order_release);
				if (!no_cache) {
					const idx_t pos = size.fetch_add(1, std::memory_order_relaxed) % max_size;
					FileMetaData* old = cache[pos];
					if (old != nullptr && old != file_data) {
						FileReader* old_reader = old->reader.exchange(nullptr,
							std::memory_order_acq_rel);
						old->reader_pos = (idx_t)-1;
						if (old_reader != nullptr && old_reader != (FileReader*)-1)
							old_reader->DecRef();
					}
					cache[pos] = file_data;
					file_data->reader_pos = pos;
				}
			}
			// AddRef is under the same lock as eviction.  Thus a cache eviction
			// cannot drop the last reference between load() and AddRef().
			if (x->AddRef()) {
				lock.unlock();
				return x;
			}
			// A stale pointer whose last cache reference was released.  Clear it
			// and retry the lookup/open path.
			if (file_data->reader.load(std::memory_order_acquire) == x)
				file_data->reader.store(nullptr, std::memory_order_release);
		}
	}
	void FileReaderCache::deletecache(FileMetaData* file_data)
	{
		if (file_data == nullptr) return;
		std::lock_guard<std::mutex> lock(mutex);
		const idx_t pos = file_data->reader_pos;
		if (pos == (idx_t)-1 || pos >= cache.size() || cache[pos] != file_data)
			return;
		cache[pos] = nullptr;
		file_data->reader_pos = (idx_t)-1;
	}
}
