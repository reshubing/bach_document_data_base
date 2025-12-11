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
		uint8_t parser_id;
		int16_t file_id;
		friend bool operator < (SingelDocInformation a, SingelDocInformation b)
		{
			if (a.doc_id == b.doc_id) {
				return a.file_id < b.file_id;
			}
			return a.doc_id > b.doc_id;
		}
	};

	// 为了有些便利，sstable_builder和file_writer混着用的，sstable_builder就是使用file_writer进行一些数据落盘操作，理论上应该全用sstable_builder封装好的
	VersionEdit* FileManager::MergeSSTable(Compaction& compaction) {
		std::vector<DocumentSSTableParser> parsers;
		std::vector<int16_t> file_ids;
		std::vector<std::vector<uint8_t>> columnar_data_correspond_parser_id_list; // 用于存放合并后的列存数据的情况，存储parser_id，用于指示字段列存的数据选用的哪个parser的数据，为了节省内存，所以用的是uint8_t，所以最多只允许256个parser合并
		std::vector<std::vector<bool>> columnar_data_is_deleted;	 // 用于标记是否删除的列存数据，true表示删除，false表示保留，与columnar_data_correspond_parser_id_list对应
		std::vector<field_value_pos_in_columnar_data_t> columnar_data_counts;
		columnar_data_counts.resize(schema->fields.size(), 0);
		columnar_data_correspond_parser_id_list.resize(schema->fields.size());
		columnar_data_is_deleted.resize(schema->fields.size());

		doc_offset_t doc_offset_now = 0;
		
		std::vector<doc_id_t> doc_id_list;
		std::vector<doc_offset_t> doc_offset_list;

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
		uint64_t new_sstable_doc_columnar_data_offset = 0;
		uint64_t new_sstable_doc_columnar_data_offset_list_offset = 0;
		std::vector<uint64_t>new_sstable_field_type_offset_list;
		for (size_t i = 0; i < parsers.size(); i++)
		{
			if(parsers[i].getNextDocMsg()) {
				q.push(SingelDocInformation(parsers[i].getNowDocId(), (uint8_t)i, file_ids[i]));
			}
		}
		auto label_id = compaction.label_id;
		auto file_id = compaction.file_id;
		auto temp_file_metadata = new FileMetaData(label_id,
			compaction.target_level, compaction.doc_id_b,
			file_id, db->Labels->GetLabelName(label_id));
		std::string file_name = temp_file_metadata->file_name;
		auto file_writer = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
		auto sst_builder = new SSTableBuilder(file_writer, db->options);
		sst_builder->setSchema(db->CollectionSchema);
		// 归并
		// 归并如果碰到两个或者多个相同的doc_id，以file_id最大的doc为准
		while (!q.empty()) {
			auto doc = q.top();
			q.pop();
			doc_id_list.push_back(doc.doc_id);
			doc_offset_now += parsers[doc.parser_id].now_doc_tree_structure.size();
			doc_offset_list.push_back(doc_offset_now);

			AnalysisDoc(parsers[doc.parser_id], doc.parser_id, false, file_writer, columnar_data_correspond_parser_id_list, columnar_data_is_deleted, columnar_data_counts);
			parsers[doc.parser_id].getNextDocMsg();
			q.push(SingelDocInformation(parsers[doc.parser_id].getNowDocId(), doc.parser_id, doc.file_id));
			while (!q.empty() && doc.doc_id == q.top().doc_id) {
				auto top_doc = q.top();
				q.pop();
				AnalysisDoc(parsers[top_doc.parser_id], top_doc.parser_id, true, file_writer, columnar_data_correspond_parser_id_list, columnar_data_is_deleted, columnar_data_counts);
				parsers[top_doc.parser_id].getNextDocMsg();
				q.push(SingelDocInformation(parsers[top_doc.parser_id].getNowDocId(), top_doc.parser_id, top_doc.file_id));
			}
		}

		sst_builder->doc_count = doc_id_list.size();

		// 落盘列存数据和掩码
		sst_builder->columnar_data_offset = file_writer->getCurrentOffset();
		std::string columnar_data_string_buffer;
		for(int i = 0; i < schema->fields.size(); i++) {
			auto field_type = schema->fields[i].type;
			for(int j = 0; j < columnar_data_correspond_parser_id_list[i].size(); j++) {
				auto parser_id = columnar_data_correspond_parser_id_list[i][j];
				auto is_deleted = columnar_data_is_deleted[i][j];
				if(!is_deleted) {
					// 记录列存数据的个数
					sst_builder->field_type_count[i]++;
				}
				//auto field_value = parsers[parser_id].getNextFieldValue(i);
				switch(field_type) {
					case FieldType::INT32:
						auto field_value = parsers[parser_id].getNextFieldValue<int32_t>(i);
						if(!is_deleted) {
							util::PutFixed(columnar_data_string_buffer, field_value);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
						}
						break;
					case FieldType::INT64:
						auto field_value = parsers[parser_id].getNextFieldValue<int64_t>(i);
						if(!is_deleted) {
							util::PutFixed(columnar_data_string_buffer, field_value);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
						}
						break;
					case FieldType::DOUBLE:
						auto field_value = parsers[parser_id].getNextFieldValue<double>(i);
						if(!is_deleted) {
							util::PutFixed(columnar_data_string_buffer, field_value);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
						}
						break;
					case FieldType::BOOL:
						auto field_value = parsers[parser_id].getNextFieldValue<bool>(i);
						if(!is_deleted) {
							util::PutFixed(columnar_data_string_buffer, field_value);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
						}
						break;
					case FieldType::ARRAY:
					case FieldType::BINARY:
					case FieldType::STRING:
						auto field_value = parsers[parser_id].getNextFieldValue<std::string>(i);
						if(!is_deleted) {
							util::PutFixed(columnar_data_string_buffer, field_value);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
						}
						break;
					default:
						break;
				}
			}

			// 落盘掩码,parser有专门读掩码的函数getNextMask
			vector<uint8_t> count.resize(schema->fields.size(), 0); // 用于计数的，每到8就读一个新的掩码uint8_t
			uint8_t write_disk_mask_count = 0; // 用于计数的，每到8就落盘一个掩码，然后清零
			vector<uint8_t> mask(schema->fields.size(), 0); // 读到的掩码
			uint8_t wirte_disk_mask = 0; // 要落盘的掩码
			for(int j = 0; j < schema->high[i]; j++) {
				for (int k = 0; k < columnar_data_correspond_parser_id_list[i].size(); k++) {
					auto parser_id = columnar_data_correspond_parser_id_list[i][k];
					auto is_deleted = columnar_data_is_deleted[i][k];
					if(count[parser_id] == 0) {
						mask[parser_id] = parsers[parser_id].getNextFieldValue<uint8_t>(i);
					}
					
					if(!is_deleted) {
						wirte_disk_mask = wirte_disk_mask | ((mask[parser_id] >> (7 - count[parser_id])) & 1);
						write_disk_mask_count = (write_disk_mask_count + 1) % 8;
						if(write_disk_mask_count == 0) {
							util::PutFixed(columnar_data_string_buffer, wirte_disk_mask);
							if(columnar_data_string_buffer.size() >= db->options->WRITE_BUFFER_SIZE) {
								file_writer->append(columnar_data_string_buffer);
								columnar_data_string_buffer.clear();
							}
							wirte_disk_mask = 0;
						}
						else {
							wirte_disk_mask <<= 1;
						}
					}
					count[parser_id] = (count[parser_id] + 1) % 8;
				}
			}
			if(write_disk_mask_count != 0) {
				util::PutFixed(columnar_data_string_buffer, wirte_disk_mask << (7 - write_disk_mask_count));
			}
			file_writer->append(columnar_data_string_buffer);

			// 记录列存数据的offset
			sst_builder->field_type_offset_list[i] = file_writer->getCurrentOffset() - sst_builder->columnar_data_offset;
		}
		
		// 落盘doc_id_list和doc_offset_list
		sst_builder->doc_msg_list_offset = file_writer->getCurrentOffset();
		sst_builder->doc_id_list = doc_id_list;
		sst_builder->doc_offset_list = doc_offset_list;
		sst_builder->doc_count = doc_id_list.size();
		sst_builder->WriteDocIdLists();
		

		// 写入列存字段的offset信息
		sst_builder->columnar_data_offset_list_offset = file_writer->getCurrentOffset();
		sst_builder->WriteRow(sst_builder->buildColumnarDataOffsetListRow());

		// 写入各种offset和doc_count
		sst_builder->WriteOffsetsAtEnd();
		// 把未落盘的数据落盘
		file_writer->flush();

		// bitmap过滤器,过滤当前sstable中是否有某个doc_id
		temp_file_metadata->filter = sst_builder->GetSSTableDocBitmap(); //获取bitmap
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
	// 解析当前parser的当前doc，并将tree_structure写入到新的sstable中，并对列存数据进行记录
	void AnalysisDoc(DocumentSSTableParser& parser, uint8_t parser_id, bool is_deleted, std::shared_ptr<FileWriter> file_writer, 
		std::vector<std::vector<uint8_t>>& columnar_data_correspond_parser_id_list, std::vector<std::vector<bool>>& columnar_data_is_deleted,  
		std::vector<field_value_pos_in_columnar_data_t>& columnar_data_counts) {
		parser.getNowDocTreeStructure();

		std::string tree_structure_string;
		if(is_deleted) {
			for(int i = 0; i < parser.now_doc_tree_structure.size(); i++) {
				tree_structure_t tree_structure = parser.now_doc_tree_structure[i];
				field_type_t field_type = parser.now_doc_metadata[i].first;
				field_value_pos_in_columnar_data_t field_value_pos_in_columnar_data = columnar_data_counts[field_type]++;
				util::PutFixed(tree_structure_string, tree_structure);
				util::PutFixed(tree_structure_string, field_type);
				util::PutFixed(tree_structure_string, field_value_pos_in_columnar_data);
				columnar_data_correspond_parser_id_list[field_type].push_back(parser_id);
				columnar_data_is_deleted[field_type].push_back(true);
			}
			file_writer->append(tree_structure_string);
		}
		else {
			for(int i = 0; i < parser.now_doc_tree_structure.size(); i++) {
				field_type_t field_type = parser.now_doc_metadata[i].first;
				columnar_data_correspond_parser_id_list[field_type].push_back(parser_id);
				columnar_data_is_deleted[field_type].push_back(false);
			}
		}

	}

	idx_t FileManager::GetFileID(
		collection_id_t collection_id, idx_t level, doc_id_t doc_id_b)
	{
		auto x = doc_id_b / util::ClacFileSize(db->options, level);
		if (FileNumList.size() <= collection_id)
			FileNumList.resize(collection_id + 1);
		if (FileNumList[collection_id].size() <= level)
			FileNumList[collection_id].resize(level + 1);
		if (FileNumList[collection_id][level].size() <= x)
			FileNumList[collection_id][level].resize(x + 1, 0);
		return FileNumList[collection_id][level][x]++;
	}
}