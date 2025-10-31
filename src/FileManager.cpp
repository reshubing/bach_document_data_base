#include "BACH/sstable/FileManager.h"
#include "BACH/db/DB.h"

namespace BACH {
	FileManager::FileManager(DB* _db) :db(_db) {}

	void FileManager::AddCompaction(Compaction& compaction)
	{
		std::unique_lock<std::mutex> lock(CompactionCVMutex);
		CompactionList.push(compaction);
		CompactionCV.notify_one();
	}

	struct SingelDocInformation {
		doc_t doc_id;
		size_t parser_id;
		int16_t file_id;
		friend bool operator < (SingelDocInformation a, SingelDocInformation b)
		{
			if (a.doc_id == b.doc_id) {
				return a.file_id < b.file_id;
			}
			return a.doc_id > b.doc_id;
		}
	};

	//把多个文件归并后生成一个新的文件，然后生成新的Version并将current_version指向这个新的version，然后旧的version如果ref为0就删除这个version并将这个version对应的文件的ref减1，如果文件ref为0则物理删除
	//合并多个sstable，对每个文件依次读取树结构，然后通过先判断是否为同一个doc_id，如果是同一个doc_id，则进行树归并。
	VersionEdit* FileManager::MergeSSTable(Compaction& compaction) {
		std::vector<DocumentSSTableParser> parsers;
		std::vector<int16_t> file_ids;
		for (auto& file : compaction.file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, db->CollectionSchema);
			if (file->level == compaction.target_level)
				file_ids.push_back(-db->options->FILE_MERGE_NUM - 10 + file->file_id);
			else
				file_ids.push_back(file->file_id + 1);
		}

		std::priority_queue<SingelDocInformation> q;
		uint64_t new_sstable_doc_msg_list_offset = 0;
		uint64_t new_sstable_doc_tree_structure_offset = 0;
		uint64_t new_sstable_doc_metadata_offset = 0;
		uint64_t new_sstable_doc_columnar_data_offset = 0;
		uint64_t new_sstable_doc_mask_offset = 0;
		uint64_t new_sstable_doc_feature_offset = 0;
		for (size_t i = 0; i < parsers.size(); i++)
		{
			if(parsers[i].getNextDocMsg()) {
				q.push(SingelDocInformation(parsers[i].getNowDocId(), (size_t)i, file_ids[i]));
			}
			new_sstable_doc_msg_list_offset += parsers[i].getDocMsgListOffset();
			new_sstable_doc_tree_structure_offset += parsers[i].getTreeStructureOffset();
			new_sstable_doc_metadata_offset += parsers[i].getMetadataOffset();
			new_sstable_doc_columnar_data_offset += parsers[i].getColumnarDataOffset();
			new_sstable_doc_mask_offset += parsers[i].getMaskOffset();
			new_sstable_doc_feature_offset += parsers[i].getFeatureOffset();
		}
		auto label_id = compaction.label_id;
		auto file_id = compaction.file_id;
		auto temp_file_metadata = new FileMetaData(label_id,
			compaction.target_level, compaction.doc_id_b,
			file_id, db->Labels->GetLabelName(label_id));
		std::string file_name = temp_file_metadata->file_name;
		auto fw = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
		auto sst_builder = new SSTableBuilder(fw, db->options);
		// 归并
		// 归并如果碰到两个或者多个相同的doc_id，进行树归并，树归并时当某个字段在多个相同的doc_id中都存在时则按照file_id最大的doc_id的值为准；墓碑标记不能消掉，除非新生成的文件在最后一层
		while (!q.empty()) {
			vector<size_t> parser_ids;
			auto doc = q.top();
			parser_ids.push_back(doc.parser_id);
			q.pop();
			while (!q.empty() && doc.doc_id == q.top().doc_id) {
				parser_ids.push_back(q.top().parser_id);
				q.pop();
			}
			// 进行树归并
			for (auto& parser_id : parser_ids) {
				parsers[parser_id].getNowDocTreeStructure();
				parsers[parser_id].getNowDocMetaData();
			}
			
			

			for (auto& parser_id : parser_ids) {
				parsers[parser_id].getNextDocMsg();
				q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), (size_t)parser_id, file_ids[parser_id]));
			}
		}

		sst_builder->ArrangeCurrentSrcInfo();
		sst_builder->SetSrcRange(new_file_src_begin, now_src_vertex_id);
		temp_file_metadata->filter = sst_builder->ArrangeSSTableInfo();
		delete sst_builder;
		temp_file_metadata->file_size = fw->file_size();

		VersionEdit* edit = new VersionEdit();
		edit->EditFileList.push_back(std::move(*temp_file_metadata));
		for (auto& file : compaction.file_list)
		{
			edit->EditFileList.push_back(std::move(*file));
			edit->EditFileList.back().deletion = true;
		}
		return edit;
	}
	idx_t FileManager::GetFileID(
		label_t label, idx_t level, vertex_t src_b)
	{
		auto x = src_b / util::ClacFileSize(db->options, level);
		if (FileNumList.size() <= label)
			FileNumList.resize(label + 1);
		if (FileNumList[label].size() <= level)
			FileNumList[label].resize(level + 1);
		if (FileNumList[label][level].size() <= x)
			FileNumList[label][level].resize(x + 1, 0);
		return FileNumList[label][level][x]++;
	}
}