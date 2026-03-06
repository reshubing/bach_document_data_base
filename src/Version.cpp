#include "BACH/sstable/Version.h"
#include "BACH/db/DB.h"

namespace BACH
{
	Version::Version(DB* _db) :
		next(NULL), epoch(0), next_epoch(-1), ref(2), db(_db) {
	}
	Version::Version(Version* _prev, VersionEdit* edit, time_t time) :
		next(NULL), epoch(std::max(_prev->epoch, time)), next_epoch(-1),
		db(_prev->db)
	{
		FileIndex = _prev->FileIndex;
		FileTotalSize = _prev->FileTotalSize;
		for (auto& i : edit->EditFileList)
		{
			if (i.deletion)
			{
				auto x = std::lower_bound(FileIndex[i.collection_id][i.level].begin(),
					FileIndex[i.collection_id][i.level].end(), &i, FileCompare);
				if ((*x)->file_id != i.file_id ||
					(*x)->doc_id_b != i.doc_id_b)
				{
					//error
					std::cout<<"delete a file that not exist"<<std::endl;
					exit(-1);
				}
				FileIndex[i.collection_id][i.level].erase(x);
				FileTotalSize[i.collection_id][i.level] -= i.file_size;
			}
			else
			{
				if (FileIndex.size() <= i.collection_id)
					FileIndex.resize(i.collection_id + 1),
					FileTotalSize.resize(i.collection_id + 1);
				if (FileIndex[i.collection_id].size() <= i.level)
					FileIndex[i.collection_id].resize(i.level + 1),
					FileTotalSize[i.collection_id].resize(i.level + 1);
				auto x = std::upper_bound(FileIndex[i.collection_id][i.level].begin(),
					FileIndex[i.collection_id][i.level].end(), &i, FileCompare);
				auto f = new FileMetaData(std::move(i));
				FileIndex[i.collection_id][i.level].insert(x, f);
				FileTotalSize[i.collection_id][i.level] += i.file_size;
			}
		}
		for (auto& i : FileIndex)
			for (auto& j : i)
				for (auto& k : j)
					k->ref.fetch_add(1, std::memory_order_relaxed);
		_prev->next = this;
		_prev->next_epoch = epoch;
	}
	Version::~Version()
	{
		if (size_entry != NULL)
			size_entry->delete_entry();
		for (auto& i : FileIndex)
			for (auto& j : i)
				for (auto& k : j)
				{
					auto r = k->ref.fetch_add(-1);
					if (r == 1)
					{
						unlink((db->options->STORAGE_DIR + "/"
							+ k->file_name).c_str());
						//if(k->filter->size() == util::ClacFileSize(db->options, k->level))
						delete k->filter;
						if (k->reader != NULL)
							delete k->reader;
						db->ReaderCaches->deletecache(k);
						delete k;
					}
				}
	}

	Compaction* Version::GetCompaction(VersionEdit* edit, bool force_level)
	{
		collection_id_t collection_id = edit->EditFileList.begin()->collection_id;
		idx_t level = edit->EditFileList.begin()->level;
		Compaction* c = NULL;

		// 如果是最后一层，不需要继续合并
		if (level >= db->options->MAX_LEVEL - 1)
		{
			return c;
		}

		// 检查当前层是否超过了最大SSTable数量限制
		if (FileIndex.size() <= collection_id || FileIndex[collection_id].size() <= level)
		{
			return c; // 当前层没有文件，不需要合并
		}

		size_t current_sstable_count = FileIndex[collection_id][level].size();
		size_t max_sstable_count = db->options->GetMaxSSTableCountForLevel(level);

		// 如果当前层SSTable数量未超过限制，则不需要合并
		if (current_sstable_count <= max_sstable_count)
		{
			return c;
		}

		// 找到当前层 file_id 最小的 k 个文件（最旧的 k个sstable）
		size_t k = current_sstable_count - max_sstable_count;
		auto& level_files = FileIndex[collection_id][level];

		// 使用 partial_sort_copy 获取最小的 k 个元素（不改变原数组顺序）
		std::vector<FileMetaData*> min_k_files(k);
		std::partial_sort_copy(
			level_files.begin(), level_files.end(),
			min_k_files.begin(), min_k_files.end(),
			[](FileMetaData* a, FileMetaData* b) {
				return a->file_id < b->file_id;
			});

		c = new Compaction();
		// 将 k 个最小的文件放入 merge_file_list
		doc_id_t min_doc_id_b = std::numeric_limits<doc_id_t>::max();
		doc_id_t max_doc_id_e = std::numeric_limits<doc_id_t>::min();
		for (size_t i = 0; i < k; ++i) {
			c->merge_file_list.push_back(min_k_files[i]);
			min_k_files[i]->merging = true;
			if (min_k_files[i]->doc_id_b < min_doc_id_b) {
				min_doc_id_b = min_k_files[i]->doc_id_b;
			}
			if (min_k_files[i]->doc_id_e > max_doc_id_e) {
				max_doc_id_e = min_k_files[i]->doc_id_e;
			}
		}

		c->doc_id_b = min_doc_id_b;
		c->label_id = collection_id;
		c->target_level = level + 1;

		// 找到 level + 1 层所有与 merge_file_list 中文件重叠的文件
		if (FileIndex[collection_id].size() > level + 1) {
			auto& next_level_files = FileIndex[collection_id][level + 1];
			auto iter1 = std::lower_bound(next_level_files.begin(), next_level_files.end(),
				std::make_pair(min_doc_id_b, (idx_t)0), FileCompareWithPair);
			auto iter2 = std::lower_bound(next_level_files.begin(), next_level_files.end(),
				std::make_pair(max_doc_id_e + 1, (idx_t)0), FileCompareWithPair);

			for (auto i = iter1; i != iter2; ++i) {
				if (!(*i)->merging) {
					c->original_file_list.push_back(*i);
					(*i)->merging = true;
				}
			}
		}

		return c;
	}

	bool Version::AddRef()
	{
		idx_t k;
		do
		{
			k = ref.load();
			if(k == 0)
				return false;
		} while (!ref.compare_exchange_weak(k, k + 1));
		return true;
	}
	void Version::DecRef()
	{
		auto k = ref.fetch_add(-1);
		if (k == 1)
			delete this;
	}
	void Version::AddSizeEntry(std::shared_ptr < SizeEntry > x)
	{
		size_entry = x;
	}

	VersionIterator::VersionIterator(Version* _version, collection_id_t _collection_id, doc_id_t _doc_id)
		: version(_version), collection_id(_collection_id), doc_id(_doc_id), file_size(1),
		size(version->db->options->MEMORY_MERGE_NUM)
	{
		if (version->FileIndex.size() <= collection_id)
		{
			end = true;
			return;
		}
		nextlevel();
	}
	FileMetaData* VersionIterator::GetFile() const
	{
		if (end)
			return NULL;
		return version->FileIndex[collection_id][level][idx];
	}
	void VersionIterator::next()
	{
		if (end)
			return;
		if (idx == 0 || version->FileIndex[collection_id][level][--idx]->doc_id_b != doc_id * file_size)
			nextlevel();
	}

	void VersionIterator::nextlevel()
	{
		++level;
		doc_id = doc_id / size;
		file_size *= size;
		size = version->db->options->FILE_MERGE_NUM;
		while (level < version->FileIndex[collection_id].size() && !findDocId())
		{
			++level;
			doc_id = doc_id / size;
			file_size *= size;
		}
		if (level == version->FileIndex[collection_id].size())
			end = true;
	}
	bool VersionIterator::findDocId()
	{
		if (version->FileIndex[collection_id][level].empty())
			return false;
		auto x = std::lower_bound(version->FileIndex[collection_id][level].begin(),
			version->FileIndex[collection_id][level].end(),
			std::make_pair(doc_id * file_size + 1, 0),
			FileCompareWithPair);
		if (x == version->FileIndex[collection_id][level].begin())
			return false;
		idx = x - version->FileIndex[collection_id][level].begin() - 1;
		if (version->FileIndex[collection_id][level][idx]->doc_id_b != doc_id * file_size)
			return false;
		return true;
	}
	bool FileCompareWithPair(FileMetaData* lhs, std::pair<vertex_t, idx_t> rhs)
	{
		return lhs->doc_id_b == rhs.first ?
			lhs->file_id < rhs.second : lhs->doc_id_b < rhs.first;
	}
	bool FileCompare(FileMetaData* lhs, FileMetaData* rhs)
	{
		return lhs->doc_id_b == rhs->doc_id_b ?
			lhs->file_id < rhs->file_id : lhs->doc_id_b < rhs->doc_id_b;
	}
}