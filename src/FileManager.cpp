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
	
	/* 
	// 版本2，可只改doc中一个字段，从而执行树合并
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
			vector<uint16_t> new_sstable_doc_tree_structure;
			vector<std::pair<uint16_t, uint16_t>> new_sstable_doc_metadata;
			merging_tree(parsers, file_ids, parser_ids, new_sstable_doc_tree_structure, new_sstable_doc_metadata);
			// todo() 将new_sstable_doc_tree_structure和new_sstable_doc_metadata写入到新的sstable中,以及doc_id和相关信息进行记录

			for (auto& parser_id : parser_ids) {
				parsers[parser_id].getNextDocMsg();
				q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), (size_t)parser_id, file_ids[parser_id]));
			}
		}

		// todo() 整理整个新的sstable的信息，包括doc_id列表写入
		temp_file_metadata->filter = sst_builder->ArrangeSSTableInfo(); //获取布隆过滤器filter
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
		size_t index_in_parser_ids;
		size_t field_type_index;
		FieldValue value;

		friend bool operator< (const TreePointInformation& a, const TreePointInformation& b) {
			if (a.field_type_index != b.field_type_index) {
				return a.field_type_index < b.field_type_index;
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
	// is_continue_to_merge用于当前对应的parser_id是否继续进行树合并;parser_ids用于记录当前需要进行树合并的parser_id(parser_id即为parsers的index);
	void merging_tree(vector<DocumentSSTableParser>& parsers, vector<int16_t>& file_ids, vector<size_t> parser_ids, vector<uint_16_t>& new_sstable_doc_tree_structure, vector<std::pair<uint16_t, uint16_t>>& new_sstable_doc_metadata) {
		std::priority_queue<TreePointInformation> q;
		std::vector<uint16_t> counts; 
		uint16_t child_node_count = 0;
		size_t new_sstable_doc_tree_structure_size = new_sstable_doc_tree_structure.size();
		new_sstable_doc_tree_structure.push_back(0); // 先占个位置
		for (int i = 0; i < parser_ids.size(); i++) {
			auto now_parser = parsers[parser_ids[i]];
			counts.push_back(now_parser.now_doc_tree_structure[now_parser.now_doc_tree_structure_index++]);
			auto now_doc_metadata_field_index = now_parser.now_doc_metadata[now_parser.now_doc_tree_structure_index].first;
			auto field_type = schema->fields[now_doc_metadata_field_index].type;
			// 获取FieldValue
			FieldValue field_val = createFieldValue(now_parser, now_doc_metadata_field_index, field_type);	
			TreePointInformation info{
				i,
				field_type,
				field_val
			};
			q.push(info);
		}
		while (!q.empty()) {
			vector<size_t> next_to_merge_index;
			auto info = q.top();
			q.pop();
			child_node_count ++;
			
			auto now_parser = parsers[parser_ids[info.index_in_parser_ids]];

			// 说明当前已经遍历到叶子节点了
			if (now_parser.now_doc_tree_structure[now_parser.now_doc_tree_structure_index] == 0) {
				vector<TreePointInformation> same_field_type_and_value_info;
				same_field_type_and_value_info.push_back(info);
				auto now_field_type_index = info.field_type_index;
				while (!q.empty() && now_field_type_index == q.top().field_type_index) {
					// 这些值，连带info.val，都应该放一起，按照file文件id找文件id最大的当正确最新值写入新的sstable中
					same_field_type_and_value_info.push_back(q.top());
					q.pop();
				}
				// 按照file_ids找文件id最大的当正确最新值写入新的sstable中
				int16_t max_file_id = -1;
				int16_t max_file_id_index = -1;
				for (size_t i = 0; i < same_field_type_and_value_info.size(); i++) {
					if (file_ids[parser_ids[same_field_type_and_value_info[i].index_in_parser_ids]] > max_file_id) {
						max_file_id = file_ids[parser_ids[same_field_type_and_value_info[i].index_in_parser_ids]];
						max_file_id_index = i;
					}
				}
				// todo()把same_field_type_and_value_info[max_file_id_index]的value写入到新的sstable中
				// 写入后，返回一个数值，代表这个value在列存字段的offset,即offset_in_columnar_data
				auto offset_in_columnar_data;

				for (auto& info : same_field_type_and_value_info) {
					auto now_parser = parsers[parser_id[info.index_in_parser_ids]];
					now_parser.now_doc_tree_structure_index ++;
					counts[info.index_in_parser_ids] --;
					if(counts[info.index_in_parser_ids] == 0) {
						continue;
					}
					FieldValue field_val = createFieldValue(now_parser, now_parser.now_doc_metadata[now_parser.now_doc_tree_structure_index].first, info.field_type);
					TreePointInformation new_info{
						info.index_in_parser_ids,
						now_parser.now_doc_metadata[now_parser.now_doc_tree_structure_index].first,
						field_val
					};
					q.push(new_info);
				}
				new_sstable_doc_tree_structure.push_back(0);
				new_sstable_doc_metadata.push_back(std::make_pair(now_field_type_index, offset_in_columnar_data));
			}
			else { // 当前不是叶子节点,需要进行递归
				next_to_merge_index.push_back(info.index_in_parser_ids);
				while (!q.empty() && info.field_type_index == q.top().field_type_index && info.value == q.top().value) {
					next_to_merge_index.push_back(q.top().index_in_parser_ids);
					q.pop();
				}
				// todo() 把info.value写入到新的sstable中,同样返回一个数值，代表这个value在列存字段的offset,即offset_in_columnar_data
				auto offset_in_columnar_data;
				new_sstable_doc_metadata.push_back(std::make_pair(info.field_type_index, offset_in_columnar_data));
				vector<size_t> next_to_merge_parser_ids;
				for (auto& index : next_to_merge_index) {
					next_to_merge_parser_ids.push_back(parser_ids[index]);
				}
				merging_tree(parsers, file_ids, next_to_merge_parser_ids, new_sstable_doc_tree_structure, new_sstable_doc_metadata);
				for (auto& index : next_to_merge_index) {
					auto now_parser = parsers[parser_ids[index]];
					counts[index] --;
					if(counts[index] == 0) {
						continue;
					}
					FieldValue field_val = createFieldValue(now_parser, now_parser.now_doc_metadata[now_parser.now_doc_tree_structure_index].first, info.field_type);
					TreePointInformation new_info{
						index,
						now_parser.now_doc_metadata[now_parser.now_doc_tree_structure_index].first,
						field_val
					};
					q.push(new_info);
				}	
			}
		}
		new_sstable_doc_tree_structure[new_sstable_doc_tree_structure_size] = child_node_count; // 之前是占位的0，现在改成正确值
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
	*/

	// 版本1 每次修改只能改一整个doc，合并时直接以file_id最大的doc为准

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
		// 归并如果碰到两个或者多个相同的doc_id，以file_id最大的doc为准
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
			vector<uint16_t> new_sstable_doc_tree_structure;
			vector<std::pair<uint16_t, uint16_t>> new_sstable_doc_metadata;
			merging_tree(parsers, file_ids, parser_ids, new_sstable_doc_tree_structure, new_sstable_doc_metadata);
			// todo() 将new_sstable_doc_tree_structure和new_sstable_doc_metadata写入到新的sstable中,以及doc_id和相关信息进行记录

			for (auto& parser_id : parser_ids) {
				parsers[parser_id].getNextDocMsg();
				q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), (size_t)parser_id, file_ids[parser_id]));
			}
		}

		// todo() 整理整个新的sstable的信息，包括doc_id列表写入
		temp_file_metadata->filter = sst_builder->ArrangeSSTableInfo(); //获取布隆过滤器filter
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