#include "BLEND/sstable/Version.h"
#include "BLEND/db/DB.h"
#include <cstdlib>

namespace BLEND
{
	Version::Version(DB* _db) :
		next(NULL), epoch(0), next_epoch(-1), ref(2), db(_db) {
	}
	Version::Version(Version* _prev, VersionEdit* edit, time_t time) :
		next(NULL), epoch(std::max(_prev->epoch, time)), next_epoch(-1),
		ref(2), db(_prev->db)  // 初始化 ref 为 2 (current_version + 可能的读事务)
	{
		FileIndex = _prev->FileIndex;
		FileTotalSize = _prev->FileTotalSize;
		// 继承上一个版本尚未落盘的 pending shards（immutable memtable），
		// 这样新版本的读者仍能看到这些尚未 flush 完成的数据；
		// flush 完成后由 CompactLoop 调用 RemovePendingShard 精确移除已落盘的 shard。
		pending_shards = _prev->pending_shards;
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
		for (auto& i : FileIndex)
			for (auto& j : i)
				for (auto& k : j)
				{
					auto r = k->ref.fetch_add(-1);
					if (r == 1)
					{
						if (!std::getenv("BLEND_KEEP_FILES"))
							unlink((db->options->STORAGE_DIR + "/" + k->file_name).c_str());
						//if(k->filter->size() == util::ClacFileSize(db->options, k->level))
						delete k->filter;
						// 释放 slot 持有的那个初始引用（FileReader 创建时 ref=1）。
						// 若此刻仍有归并/查询线程借用该 reader（AddRef 过），DecRef 只会
						// 减到该借用计数、不会立即销毁，等借用者用完 DecRef 归零后才真正
						// delete，从而彻底消除「借用中的 FileReader 被并发裸 delete」的悬垂读。
						FileReader* rd = k->reader.load();
						if (rd != NULL && rd != (FileReader*)-1)
							rd->DecRef();
						db->ReaderCaches->deletecache(k);
						delete k;
					}
				}
	}

	Compaction* Version::GetCompaction(VersionEdit* edit, bool force_level)
	{
		if (edit == nullptr || edit->EditFileList.empty()) return nullptr;
		collection_id_t collection_id = edit->EditFileList.begin()->collection_id;
		idx_t level = edit->EditFileList.begin()->level;
		Compaction* c = NULL;

		// A publication may insert a level-1/level-2 output while the source
		// level itself is already below its threshold.  Looking only at the
		// first deletion in edit (usually an L0 file) leaves those higher-level
		// backlogs permanently stranded.  Choose the lowest currently
		// overfull level for this collection, so compaction cascades naturally
		// on the next publication and VersionIterator's non-overlap invariant is
		// restored before a quiescent query snapshot is taken.
		if (FileIndex.size() <= collection_id)
		{
			return c;
		}
		bool found_overfull = false;
		for (idx_t candidate_level = 0;
			 candidate_level + 1 < db->options->MAX_LEVEL;
			 ++candidate_level) {
			if (FileIndex[collection_id].size() <= candidate_level) continue;
			auto& candidate_files = FileIndex[collection_id][candidate_level];
			size_t available = 0;
			for (auto* f : candidate_files) if (!f->merging) ++available;
			if (available > db->options->GetMaxSSTableCountForLevel(candidate_level)) {
				level = candidate_level;
				found_overfull = true;
				break;
			}
		}
		if (!found_overfull) return c;

		size_t max_sstable_count = db->options->GetMaxSSTableCountForLevel(level);
		if (FileIndex[collection_id].size() <= level) return c;
		auto& level_files = FileIndex[collection_id][level];

		// 仅在「未参与其他 compaction」的文件中挑选合并对象。
		// 否则同一个文件可能被先后两个 compaction 都选入 merge_file_list，
		// 第一个 compaction 删除它后，第二个 compaction 再次尝试删除时会触发
		// "delete a file that not exist" 而 exit。
		std::vector<FileMetaData*> candidates;
		candidates.reserve(level_files.size());
		for (auto* f : level_files)
		{
			if (!f->merging)
				candidates.push_back(f);
		}

		// 未参与合并的文件数未超过限制，则不需要合并
		// （已在排队中的 compaction 落盘后会进一步降低该层文件数量）。
		if (candidates.size() <= max_sstable_count)
		{
			return c;
		}

		// 找到候选中 file_id 最小的 k 个文件（最旧的 k 个 sstable）
		size_t k = candidates.size() - max_sstable_count;

		// 限制单次 compaction 规模：一次最多合并 MAX_COMPACTION_FILES 个低层文件。
		// 剩余积压不会丢失——合并完成后 ProgressVersion 会再次调用 GetCompaction，
		// 且 MergeSSTable 的 EditFileList 首元素是被合并的低层文件（level=L），
		// 故 begin()->level==L，级联会继续对该层剩余超标文件触发合并，直至降到阈值内。
		// 选出的是 file_id 最小（最旧）的 k 个，doc_id 范围只会更窄，因此 original_file_list
		// （下一层重叠文件）只会更少，不会放大合并规模。
		if (k > db->options->MAX_COMPACTION_FILES) {
			k = db->options->MAX_COMPACTION_FILES;
		}

		// 使用 partial_sort_copy 获取最小的 k 个元素
		std::vector<FileMetaData*> min_k_files(k);
		std::partial_sort_copy(
			candidates.begin(), candidates.end(),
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

		c->label_id = collection_id;
		c->target_level = level + 1;

		// 找到 level + 1 层所有与 merge_file_list 中文件范围重叠的文件。
		// level+1 层文件不重叠且按 doc_id_b 升序（doc_id_e 随之严格递增），
		// 故重叠区间为 [首个 doc_id_e >= min_doc_id_b 的文件, 首个 doc_id_b > max_doc_id_e 的文件)。
		// 注意：下界必须按 doc_id_e 而非 doc_id_b，否则会漏掉 doc_id_b < min_doc_id_b
		// 但 doc_id_e >= min_doc_id_b 的文件（非桶对齐后这类跨越边界的文件是合法的）。
		if (FileIndex[collection_id].size() > level + 1) {
			auto& next_level_files = FileIndex[collection_id][level + 1];
			auto iter1 = std::lower_bound(next_level_files.begin(), next_level_files.end(),
				min_doc_id_b,
				[](FileMetaData* f, doc_id_t target) { return f->doc_id_e < target; });
			auto iter2 = std::lower_bound(next_level_files.begin(), next_level_files.end(),
				std::make_pair(max_doc_id_e + 1, (idx_t)0), FileCompareWithPair);

			bool receiver_busy = false;
			for (auto i = iter1; i != iter2; ++i) {
				if ((*i)->merging) {
					receiver_busy = true;
					break;
				}
			}
			if (receiver_busy) {
				// A correct leveling merge must include every overlapping file in
				// the receiving level. Publishing without a busy receiver creates
				// overlapping higher-level files and loses version precedence.
				for (auto* f : c->merge_file_list) f->merging = false;
				delete c;
				return nullptr;
			}
			for (auto i = iter1; i != iter2; ++i) {
				c->original_file_list.push_back(*i);
				(*i)->merging = true;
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
	void Version::AddDocumentShard(std::shared_ptr<DocumentShard> shard, time_t time_begin, time_t time_end, collection_id_t collection_id)
	{
		if (shard) {
			pending_shards.emplace_back(shard, time_begin, time_end, collection_id);
		}
	}

	std::shared_ptr<DocumentShard> Version::GetPendingShardForRead(collection_id_t collection_id, time_t read_time) const
	{
		// 从最新的pending shard开始查找（后加入的shard时间戳更新）
		for (auto it = pending_shards.rbegin(); it != pending_shards.rend(); ++it) {
			if (it->collection_id == collection_id) {
				// 检查read_time是否在shard的时间范围内
				// read_time <= time_end 表示读者能看到这个shard的数据
				if (read_time <= it->time_end) {
					return it->shard;
				}
			}
		}
		return nullptr;
	}

	void Version::RemovePendingShard(std::shared_ptr<DocumentShard> shard)
	{
		auto it = std::remove_if(pending_shards.begin(), pending_shards.end(),
			[&shard](const PendingShardInfo& info) {
				return info.shard == shard;
			});
		pending_shards.erase(it, pending_shards.end());
	}

	void Version::RemoveExpiredPendingShards(time_t safe_read_time)
	{
		// 移除所有 time_end < safe_read_time 的 pending shards
		// 这些 shard 已经不会被任何活跃事务读取
		auto it = std::remove_if(pending_shards.begin(), pending_shards.end(),
			[safe_read_time](const PendingShardInfo& info) {
				return info.time_end < safe_read_time;
			});
		size_t removed_count = std::distance(it, pending_shards.end());
		pending_shards.erase(it, pending_shards.end());

		if (removed_count > 0) {
			std::cout << "Removed " << removed_count << " expired pending shards (safe_read_time: "
			          << safe_read_time << ")" << std::endl;
		}
	}

	VersionIterator::VersionIterator(Version* _version, collection_id_t _collection_id, doc_id_t _doc_id)
		: version(_version), collection_id(_collection_id), doc_id(_doc_id)
	{
		if (version->FileIndex.size() <= collection_id)
		{
			end = true;
			return;
		}
		advanceToNextCoveringLevel();
	}
	FileMetaData* VersionIterator::GetFile() const
	{
		if (end || pos >= covering_files.size())
			return NULL;
		return covering_files[pos];
	}
	void VersionIterator::next()
	{
		if (end)
			return;
		++pos;
		if (pos >= covering_files.size())
		{
			++level;
			advanceToNextCoveringLevel();
		}
	}

	// 从当前 level 起逐层查找第一个含覆盖 doc_id 文件的层，填充 covering_files。
	// 文件按 (doc_id_b, file_id) 升序排列：
	//   - L>=1 层文件不重叠（Sort-Merge 产出），至多一个文件覆盖目标 doc_id，用二分快速定位；
	//   - L0 层文件允许重叠（并发 flush 产生），需扫描所有 doc_id_b <= doc_id 的文件。
	// 覆盖文件按 file_id 降序排列（新→旧），保证点查优先命中最新版本。
	void VersionIterator::advanceToNextCoveringLevel()
	{
		covering_files.clear();
		pos = 0;
		while (level < (idx_t)version->FileIndex[collection_id].size())
		{
			auto& files = version->FileIndex[collection_id][level];
			if (!files.empty())
			{
				// 第一个 doc_id_b > doc_id 的文件位置；其之前的文件 doc_id_b <= doc_id
				auto upper = std::upper_bound(files.begin(), files.end(), doc_id,
					[](doc_id_t target, FileMetaData* f) { return target < f->doc_id_b; });
				if (level == 0)
				{
					// L0 可能重叠：逆序扫描所有 doc_id_b <= doc_id 的文件
					for (auto it = upper; it != files.begin(); )
					{
						--it;
						if ((*it)->doc_id_e >= doc_id)
							covering_files.push_back(*it);
					}
				}
				else
				{
					// L>=1 不重叠：仅检查 doc_id_b <= doc_id 中最大的那个文件
					if (upper != files.begin())
					{
						auto* f = *(upper - 1);
						if (f->doc_id_e >= doc_id)
							covering_files.push_back(f);
					}
				}
			}
			if (!covering_files.empty())
			{
				// 按 file_id 降序（新→旧）
				std::sort(covering_files.begin(), covering_files.end(),
					[](FileMetaData* a, FileMetaData* b) { return a->file_id > b->file_id; });
				return;
			}
			++level;
		}
		end = true;
	}
	bool FileCompareWithPair(FileMetaData* lhs, std::pair<doc_id_t, idx_t> rhs)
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
