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
		doc_id_t doc_id_b = edit->EditFileList.begin()->doc_id_b;
		Compaction* c = NULL;
		// if (force_level)
		// {
		// 	c = new Compaction();
		// 	c->doc_id_b = doc_id_b;
		// 	c->collection_id = collection_id;
		// 	c->target_level = level;
		// 	auto iter = std::lower_bound(FileIndex[collection_id][level].begin(),
		// 		FileIndex[collection_id][level].end(),
		// 		std::make_pair(doc_id_b + 1, (idx_t)0),
		// 		FileCompareWithPair);
		// 	if (iter == FileIndex[collection_id][level].end() || (*iter)->doc_id_b != doc_id_b)
		// 		return NULL;
		// 	for (; iter != FileIndex[collection_id][level].end() && (*iter)->doc_id_b == doc_id_b; --iter)
		// 		if (!(*iter)->merging)
		// 		{
		// 			c->file_list.push_back(*iter);
		// 			(*iter)->merging = true;
		// 			if (iter == FileIndex[collection_id][level].begin())
		// 				break;
		// 		}
		// 		else
		// 		{
		// 			break;
		// 		}
		// 	if (c->file_list.size() <= 1)
		// 	{
		// 		for (auto i : c->file_list)
		// 			i->merging = false;
		// 		delete c;
		// 		c = NULL;
		// 	}
		// }
		if (level == db->options->MAX_LEVEL - 1)
		{
			return c;
		}
		vertex_t num = util::ClacFileSize(
			db->options, level) * db->options->FILE_MERGE_NUM;
		vertex_t tmp = (num == 0) ? 0 : doc_id_b / num;
		auto iter1 = std::lower_bound(FileIndex[collection_id][level].begin(),
			FileIndex[collection_id][level].end(),
			std::make_pair(tmp * num, (idx_t)0),
			FileCompareWithPair);
		auto iter2 = std::lower_bound(FileIndex[collection_id][level].begin(),
			FileIndex[collection_id][level].end(),
			std::make_pair((tmp + 1) * num, (idx_t)0),
			FileCompareWithPair);
		size_t cnt = 0;
		for (auto i = iter1; i != iter2; ++i)
			if (!(*i)->merging)
				cnt += (*i)->file_size;
		if (cnt < db->options->MEM_TABLE_MAX_SIZE
			* util::fast_pow(db->options->FILE_MERGE_NUM, level + 1))
		{
			if (FileTotalSize[collection_id][level] < db->options->LEVEL_0_MAX_SIZE
				* util::fast_pow(db->options->LEVEL_SIZE_RITIO, level))
				return c;
			bool flag;
			do
			{
				flag = true;
				vertex_t index = rand() % FileIndex[collection_id][level].size();
				doc_id_b = FileIndex[collection_id][level][index]->doc_id_b;
				tmp = doc_id_b / num;
				iter1 = std::lower_bound(FileIndex[collection_id][level].begin(),
					FileIndex[collection_id][level].end(),
					std::make_pair(tmp * num, (idx_t)0),
					FileCompareWithPair);
				iter2 = std::lower_bound(FileIndex[collection_id][level].begin(),
					FileIndex[collection_id][level].end(),
					std::make_pair((tmp + 1) * num, (idx_t)0),
					FileCompareWithPair);
				for (auto i = iter1; i != iter2; ++i)
					if (!(*i)->merging)
					{
						flag = false;
						break;
					}
			} while (flag);
		}
		if (c == NULL)
			c = new Compaction();
		c->doc_id_b = tmp * num;
		c->collection_id = collection_id;
		c->target_level = level + 1;
		for (auto i = iter1; i != iter2; ++i)
			if (!(*i)->merging)
			{
				c->file_list.push_back(*i);
				(*i)->merging = true;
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