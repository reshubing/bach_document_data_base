#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>
#include "FileReader.h"
#include "BLEND/utils/Options.h"

namespace BLEND
{
	struct FileMetaData;
	class FileReaderCache
	{
	public:
		FileReaderCache(idx_t _max_size, std::string _prefix);
		FileReader* find(FileMetaData* file_data);
		void deletecache(FileMetaData* file_data);
	private:
		// cache[] and FileMetaData::reader_pos are ordinary objects.  The old
		// implementation tried to coordinate replacement with per-slot atomics,
		// but readers could still race on the vector entries and on reader_pos.
		// Keep the whole cache lookup/eviction operation serialized; the actual
		// file reads happen after find() returns and are not covered by this lock.
		mutable std::mutex mutex;
		std::vector<FileMetaData*> cache;
		std::vector<std::atomic<bool>> cache_deleting;
		std::atomic<idx_t> size = 0;
		idx_t max_size;
		std::string prefix;
		bool no_cache = false;
	};
}
