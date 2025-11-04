#include "BACH/sstable/FileManager.h"
#include "BACH/db/DB.h"
#include <variant>
#include <queue>
#include <vector>

namespace BACH {
	FileManager::FileManager(DB* _db) :db(_db) {}

	using FieldValue = std::variant<
		int32_t,         // FieldType::INT32
		int64_t,         // FieldType::INT64
		double,          // FieldType::DOUBLE
		bool,            // FieldType::BOOL
		std::string      // FieldType::STRING, FieldType::ARRAY, FieldType::BINARY
	>;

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
		std::vector<uint64_t>new_sstable_field_type_offset_list;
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
			for (size_t j = 0; j < schema->fields.size(); j++) {
				if (i == 0) {
					new_sstable_field_type_offset_list.push_back(parsers[i].field_type_offset_list[j]);
				}
				else{
					new_sstable_field_type_offset_list[j] += parsers[i].field_type_offset_list[j];
				}
			}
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
			vector<bool> is_continue_to_merge(parser_ids.size(), true);
			vector<size_t> tree_structure_index(parser_ids.size(), 0);
			merging_tree(parsers, file_ids, parser_ids, is_continue_to_merge, tree_structure_index);
			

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


	struct TreePointInformation {
		size_t field_type;
		size_t parser_id;
		FieldValue value;

		friend bool operator< (const TreePointInformation& a, const TreePointInformation& b) {
			if (a.field_type != b.field_type) {
				return a.field_type < b.field_type;
			}

			// field_type相同，使用std::visit比较 value
			return std::visit([](auto&& arg_a, auto&& arg_b) -> bool {
				using T = std::decay_t<decltype(arg_a)>;
				if constexpr (std::is_arithmetic_v<T> || std::is_same_v<T, bool>) {
					return arg_a < arg_b;
				} else if constexpr (std::is_same_v<T, std::string>) {
					return arg_a < arg_b;
				} else {
					// fallback: 按variant index比较
					return a.value.index() < b.value.index();
				}
			}, a.value, b.value);
		}
	};
	// is_continue_to_merge用于当前对应的parser_id是否继续进行树合并;parser_ids用于记录当前需要进行树合并的parser_id(parser_id即为parsers的index);tree_structure_index用于记录当前树结构遍历到哪里了
	void merging_tree(vector<DocumentSSTableParser>& parsers, vector<int16_t>& file_ids, vector<size_t>& parser_ids, vector<bool>& is_continue_to_merge, vector<size_t>& tree_structure_index) {
		std::priority_queue<TreePointInformation> q;
		std::vector<uint16_t> counts; 
		counts.resize(parser_ids.size(), 0);
		for (int i = 0; i < is_continue_to_merge.size(); i++) {
			if (is_continue_to_merge[i]) {
				auto now_doc_metadata_field_index = parsers[parser_ids[i]].now_doc_metadata[tree_structure_index[i]].first;
				counts[i] = now_doc_metadata_field_index;

				auto field_type = schema->fields[now_doc_metadata_field_index].type;
				// 获取FieldValue
				FieldValue field_val = createFieldValue(parsers[parser_ids[i]], now_doc_metadata_field_index, field_type);

				// 创建TreePointInformation
				TreePointInformation info{
					now_doc_metadata_field_index,         // field_index
					parser_ids[i],                       // parser_id
					field_val                            // value
				};

				q.push(info);

				is_continue_to_merge[i] = false;
			}
		}
		while (!q.empty()) {
			auto info = q.top();
			q.pop();
			auto field_val = info.value;
			auto field_index = info.field_index;
			auto parser_id = info.parser_id;
			vector<size_t> choose_parser_ids;
			is_continue_to_merge[parser_id] = true;

			choose_parser_ids.push_back(parser_id);
			while (!q.empty() && info.field_index == q.top().field_index && info.value == q.top().value) {
				is_continue_to_merge[q.top().parser_id] = true;
				choose_parser_ids.push_back(q.top().parser_id);
				q.pop();
			}
			for (auto& choose_parser_id : choose_parser_ids) {
				merging_tree_field
			}

			
		}
	}

	FieldValue createFieldValue(DocumentSSTableParser& parser, size_t field_idx, FieldType field_type) {
		switch (field_type) {
			case FieldType::INT32:
				return parser.getNowFieldValue<int32_t>(field_idx);
			case FieldType::INT64:
				return parser.getNowFieldValue<int64_t>(field_idx);
			case FieldType::DOUBLE:
				return parser.getNowFieldValue<double>(field_idx);
			case FieldType::BOOL:
				return parser.getNowFieldValue<bool>(field_idx);
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY:
				return parser.getNowFieldValue<std::string>(field_idx);
			case FieldType::NIL:
			default:
				return std::string{""};
		}
	}
}