#include "BACH/sstable/FileManager.h"
#include "BACH/db/DB.h"
#include "BACH/memory/DocumentEntry.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include <variant>
#include <queue>
#include <vector>
#include <memory>

namespace BACH {
	FileManager::FileManager(DB* _db) :db(_db) {}

	using FieldValue = std::variant<
		int32_t,         // FieldType::INT32
		int64_t,         // FieldType::INT64
		double,          // FieldType::DOUBLE
		bool,            // FieldType::BOOL
		uint8_t,         // FieldType::UINT8
		std::string      // FieldType::STRING, FieldType::ARRAY, FieldType::BINARY
	>;

	void FileManager::AddCompaction(Compaction& compaction)
	{
		std::unique_lock<std::mutex> lock(CompactionCVMutex);
		CompactionList.push(compaction);
		CompactionCV.notify_one();
	}
	
	struct SingelDocInformation {
		doc_id_t doc_id;
		size_t parser_id;
		friend bool operator < (SingelDocInformation a, SingelDocInformation b)
		{
			return a.doc_id > b.doc_id;
		}
	};

	//把多个文件归并后生成一个新的文件，然后生成新的Version并将current_version指向这个新的version，然后旧的version如果ref为0就删除这个version并将这个version对应的文件的ref减1，如果文件ref为0则物理删除
	//合并多个sstable，对每个文件依次读取树结构，然后通过先判断是否为同一个doc_id，如果是同一个doc_id，则进行树归并。
	VersionEdit* FileManager::MergeSSTable(Compaction& compaction) {
		// 获取合并锁，防止多个线程同时修改成员变量
		std::lock_guard<std::mutex> lock(MergeMutex);

		VersionEdit* edit = new VersionEdit();
		// 从collection获取schema
		auto collection = db->collection_manager->get_collection(compaction.label_id);
		if (!collection || !collection->schema) {
			throw std::runtime_error("Collection or schema not found for collection_id: " + std::to_string(compaction.label_id));
		}
		doc_id_t doc_id_b = MAXDOCID;
		doc_id_t doc_id_e;
		for (auto file : compaction.merge_file_list) {
			if (file->doc_id_b < doc_id_b) {
				doc_id_b = file->doc_id_b;
			}
		}
		for (auto file : compaction.original_file_list) {
			if (file->doc_id_b < doc_id_b) {
				doc_id_b = file->doc_id_b;
			}
		}
		collection_schema = collection->schema;
		std::shared_ptr<FileWriter> file_writer;
		DocumentSSTableBuilder* sst_builder = nullptr;
		FileMetaData* temp_file_metadata = nullptr;
		doc_offset_t now_doc_offset = 0;
		// 初始化
		auto init_when_create_new_sstable = [&]() {
			columnar_data_correspond_parser_id_list.clear();
			columnar_data_is_deleted.clear();
			columnar_data_counts.clear();
			field_value_list.clear();
			columnar_data_correspond_parser_id_list.resize(collection_schema->fields.size());
			columnar_data_is_deleted.resize(collection_schema->fields.size());
			columnar_data_counts.resize(collection_schema->fields.size(), 0);
			field_value_list.resize(collection_schema->fields.size());
			lca_list.clear();
			null_mask_list.clear();
			sstable_size = 0;
			auto label_id = compaction.label_id;
			auto file_id = GetFileID(label_id, compaction.target_level);
			temp_file_metadata = new FileMetaData(label_id,
				compaction.target_level, doc_id_b,
				file_id, collection->name);
			std::string file_name = temp_file_metadata->file_name;
			file_writer = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
			sst_builder = new DocumentSSTableBuilder(file_writer, db->options);
			sst_builder->SetSchema(collection_schema);

			// 记录当前的doc_offset，doc_offset就是归并了一些doc之后，这些doc的tree_structure的offset（tree_structure是个三元组的列表，doc_offset就是这些三元组的个数之和）
			now_doc_offset = 0;
		};
		auto gen_sstable_file = [&]() {
			sst_builder->columnar_data_offset = sst_builder->getCurrentFileOffset();
			
			// 写入列存数据
			for (field_type_t field_id = 0; field_id < columnar_data_correspond_parser_id_list.size(); field_id++) {
				uint16_t field_count = 0;
				uint64_t field_data_len = 0;

				size_t cnt = 0;
				// 判断是否是变长字段
				bool is_variable_length_data = (collection_schema->fields[field_id].type == FieldType::STRING) 
				|| (collection_schema->fields[field_id].type == FieldType::ARRAY)
				|| (collection_schema->fields[field_id].type == FieldType::BINARY);

				// 记录变长数据的offset，这个长度跟落盘次数是一致的，需要考虑删除标记的长度，因为删除标记（如果有）和data部分是一起落盘的
				std::vector<sstable_offset_t> variable_length_data_offsets;
				sstable_offset_t now_variable_length_data_offset = 0;
				auto field_value_list_iter = field_value_list[field_id].begin();
				for (size_t j = 0; j < columnar_data_correspond_parser_id_list[field_id].size(); j++) {
					if (columnar_data_is_deleted[field_id][j]) {
						continue;
					}
					auto parser_id = columnar_data_correspond_parser_id_list[field_id][j];
					// auto [not_deleted, field_val] = getNextFieldValue(parsers[parser_id], field_id, collection_schema->fields[field_id].type, compaction.time);
					auto [not_deleted, field_val] = *field_value_list_iter;
					field_value_list_iter++;
					
					if (collection_schema->is_update_field[field_id]) { // 如果是更新字段，落盘的时候需要考虑删除标记
						// 找到第一个为true的null掩码，此时这个掩码和当前getNextFieldValue获取的field_val的值是相匹配的，如果这个值因为删除标记需要删除的话，就直接变为null，所以需要改这个null_mask_list
						while (!null_mask_list[field_id][cnt]) {
							cnt++;
						}
						if (not_deleted) { // 如果没有被打上删除标记，就正常落盘
							std::string field_val_str = serializeFieldValue(field_val);
							sst_builder->writeSingelFieldValue(field_id, field_val_str);
							field_count ++;
							field_data_len += field_val_str.size() + sizeof(time_t);
							if (is_variable_length_data) {
								now_variable_length_data_offset += field_val_str.size() + sizeof(time_t);
							}
						}
						else { // 如果被打上删除标记，就只落盘null掩码，相当于变为null了
							null_mask_list[field_id][cnt] = false;
						}
						cnt++;
					}
					else { // 如果是非更新字段，落盘的时候不需要考虑删除标记，getFieldValue获取的second就是field_val,first一定是true
						std::string field_val_str = serializeFieldValue(field_val);
						sst_builder->writeSingelFieldValue(field_id, field_val_str);
						field_count ++;
						field_data_len += field_val_str.size();
						if (is_variable_length_data) {
							now_variable_length_data_offset += field_val_str.size();
						}
					}
					if (is_variable_length_data) {
						variable_length_data_offsets.push_back(now_variable_length_data_offset);
					}
				}
				// 如果是变长字段，落盘变长数据的offset列表；定长字段无offset，所以直接不用管定长字段
				if (is_variable_length_data) {
					sst_builder->writeVariableLengthDataOffsetList(field_id, variable_length_data_offsets);
				}

				// 落盘null掩码
				sst_builder->writeNullMaskList(field_id, null_mask_list[field_id]);

				// 落盘mask
				sst_builder->writeMaskList(field_id, lca_list[field_id]);

				sst_builder->field_type_count.push_back(field_count);
				sst_builder->field_data_len.push_back(field_data_len);
				sst_builder->field_type_include_null_count.push_back(null_mask_list[field_id].size());
				sst_builder->field_type_offset_list.push_back(sst_builder->getCurrentFileOffset() - sst_builder->columnar_data_offset);
			}
			sst_builder->doc_msg_list_offset = sst_builder->getCurrentFileOffset();
			// 落盘doc_id_list和doc_offset_list
			sst_builder->writeDocIdLists();

			sst_builder->columnar_data_offset_list_offset = sst_builder->getCurrentFileOffset();
			// 落盘列存数据的offset_list
			sst_builder->writeRow(sst_builder->buildColumnarDataOffsetListRow());
			// 在文件最后写入各行的offset和doc_count
			sst_builder->doc_count = sst_builder->doc_id_list.size();
			sst_builder->writeOffsetsAtEnd();

			// 落盘文件信息
			file_writer->flush();

			// 整理整个新的sstable的文件信息
			temp_file_metadata->doc_id_e = doc_id_e;
			// 暂时用不到布隆过滤器，先不管
			temp_file_metadata->filter = nullptr;
			// temp_file_metadata->filter = sst_builder->GetSSTableDocBitmap(); //获取布隆过滤器filter
			delete sst_builder;
			temp_file_metadata->file_size = file_writer->file_size();

			edit->EditFileList.push_back(std::move(*temp_file_metadata));
		};
		init_when_create_new_sstable();

		size_t merge_file_idx = 0;
		size_t meger_file_count = compaction.merge_file_list.size();
		size_t original_file_idx = meger_file_count;
		

		std::vector<DocumentSSTableParser> parsers;
		std::vector<int> file_ids;
		for (auto& file : compaction.merge_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, collection_schema);
			file_ids.push_back(1);		
		}
		for (auto& file : compaction.original_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, collection_schema);
			file_ids.push_back(-1);
		}

		std::priority_queue<SingelDocInformation> q;
		if(parsers[merge_file_idx].getNextDocMsg()) {
			q.push(SingelDocInformation(parsers[merge_file_idx].getNowDocId(), merge_file_idx));
		}
		if(parsers[original_file_idx].getNextDocMsg()) {
			q.push(SingelDocInformation(parsers[original_file_idx].getNowDocId(), original_file_idx));
		}
		
		// LCA的存储结构已经在类成员中定义

		// 归并
		// 归并如果碰到两个或者多个相同的doc_id，进行树归并，树归并时当某个字段在多个相同的doc_id中都存在时则按照file_id最大的doc_id的值为准
		// 如果树归并时多个字段都被删除（删除标记时间戳<compaction.time），则将其置为null，也就是字段值不写入新的sstable中，将null掩码处置为0
		while (!q.empty()) {
			vector<size_t> parser_ids;
			auto doc = q.top();
			parser_ids.push_back(doc.parser_id);
			q.pop();
			while (!q.empty() && doc.doc_id == q.top().doc_id) {
				parser_ids.push_back(q.top().parser_id);
				q.pop();
			}
			// 获取当前parser的当前doc_id对应的树结构
			for (auto& parser_id : parser_ids) {
				parsers[parser_id].getNextDocTreeStructure();
			}
			// 清理单个json的临时变量
			new_sstable_doc_tree_structure.clear();
			new_sstable_doc_metadata.clear();
			fa_point_list.clear();
			prev_same_field_type_pos_in_json_pool.clear();
			prev_same_field_type_pos_in_json_pool.resize(collection_schema->fields.size(), 0);
			dp.clear();
			
			new_sstable_doc_metadata.push_back(std::make_pair(0, 0)); // 头节点是个虚拟节点，理论上不需要存，但是为了方便不易错以及把 new_sstable_doc_tree_structure 和 new_sstable_doc_metadata 一对一对齐，所以加了个空的当填充物
			fa_point_list.push_back(0); // 同样这个头节点已经没有父节点了，所以直接填0
			merging_tree(parsers, file_ids, parser_ids, compaction.time);
			sst_builder->writeSingelJsonTreeStructure(new_sstable_doc_tree_structure, new_sstable_doc_metadata);
			
			// 更新当前的doc_offset，以三元组(csr,field_type,field_value_pos_in_columnar_data)来代表一个树节点，doc_offset就是已经归并的树结构的三元组的个数之和
			now_doc_offset += new_sstable_doc_tree_structure.size();

			// 向 sst_builder 中的doc_id_list和doc_offset_list中添加数据
			sst_builder->doc_id_list.push_back(doc.doc_id);
			sst_builder->doc_offset_list.push_back(now_doc_offset);

			for (auto parser_id : parser_ids) {
				if (parsers[parser_id].getNextDocMsg()) {
					q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), parser_id));
				}
				else {
					// 如果这个parser已经没有doc了，就继续添加这个parser的下一个parser的第一个doc到优先队列中，直到这个parser没有doc了为止
					if (parser_id < meger_file_count) { // 如果是meger_file_list，就继续添加这个meger_file_list的下一个文件的第一个doc
						merge_file_idx++;
						if (merge_file_idx < meger_file_count) {
							if (parsers[merge_file_idx].getNextDocMsg()) {
								q.push(SingelDocInformation(parsers[merge_file_idx].getNowDocId(), merge_file_idx));
							}
						}
					}
					else { // 如果是原文件，就继续添加这个原文件的下一个文件的第一个doc
						original_file_idx++;
						if (original_file_idx < file_ids.size()) {
							if (parsers[original_file_idx].getNextDocMsg()) {
								q.push(SingelDocInformation(parsers[original_file_idx].getNowDocId(), original_file_idx));
							}	
						}
					}
				}
			}
			
			if (sstable_size >= db->options->SSTABLE_SIZE_LIMIT) {
				doc_id_e = doc.doc_id;
				gen_sstable_file();
				doc_id_b = q.top().doc_id;
				init_when_create_new_sstable();
			}
		}
		gen_sstable_file();
		
		for (auto& file : compaction.merge_file_list)
		{
			edit->EditFileList.push_back(std::move(*file));
			edit->EditFileList.back().deletion = true;
		}
		for (auto& file : compaction.original_file_list)
		{
			edit->EditFileList.push_back(std::move(*file));
			edit->EditFileList.back().deletion = true;
		}
		return edit;
	}

	struct TreePointInformation {
		size_t parser_id_in_parsers;
		field_type_t field_id;
		uint8_t not_leaf_value;
		bool is_null;

		/* 对于叶子节点 */
		// 先按照field_id排序，然后field_id相同情况下，就先看是否is_null了，如果is_null就排在后面，如果is_null相同，就看not_leaf_value，not_leaf_value小的排在前面
		// 其实如果is_null相同就无所谓了，因为这样not_leaf_value也一定是一样无意义的0，不会影响排序结果
		// 排序同类型的，一定是not_null的在前面

		/* 对于非叶子节点 */
		// not_null的排在前面，非not_null的排在后面，not_null的按照not_leaf_value排序，如果not_leaf_value相同，就可以合并
		// 如果非not_null，同理，其not_leaf_value肯定是一样的，因为都是没有意义的-1，所以也是进行合并
		// 总结就是对于非叶子节点，非not_null的根据not_leaf_value，not_leaf_value一样的进行合并；not_null的就直接全合并，因为not_null只需要一个就行

		friend bool operator< (const TreePointInformation& a, const TreePointInformation& b) {
			if (a.field_id != b.field_id) {
				return a.field_id < b.field_id;
			}
			if (a.is_null != b.is_null) {
				return a.is_null > b.is_null;
			}
			return a.not_leaf_value < b.not_leaf_value;
		}
	};
	// parser_ids用于记录当前需要进行树合并的parser_id(parser_id即为parsers的index);
	void FileManager::merging_tree(vector<DocumentSSTableParser>& parsers, vector<int>& file_ids, vector<size_t>& parser_ids, time_t time) {
		std::priority_queue<TreePointInformation> q;
		std::vector<uint16_t> counts; 
		counts.resize(parsers.size(), 0);
		uint16_t child_node_count = 0;
		// new_sstable_doc_tree_structure_size主要是为了之后改下面占位的这个地方的值的 
		size_t new_sstable_doc_tree_structure_size = new_sstable_doc_tree_structure.size();
		new_sstable_doc_tree_structure.push_back(0); // 先占个位置
		for (size_t i = 0; i < parser_ids.size(); i++) {
			// 边界检查
			if (parser_ids[i] >= parsers.size()) {
				// 跳过无效的parser索引
				continue;
			}
			auto& now_parser = parsers[parser_ids[i]];
			size_t old_index = now_parser.incrementAndGetNowDocTreeStructureIndex();
			counts[parser_ids[i]] = now_parser.getNowDocTreeStructure()[old_index];
			auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;
			if (collection_schema->is_leaf[now_field_id]) {
				// 如果是叶子节点，就可以暂时不读Field Value值，因为归并的时候就可以不用区分了，非叶子节点可能会存在field id一样，但是value值不一样的，代表不同的group；
				// 但是叶子节点，就不会存在这种情况，因为保证叶子节点是唯一的，也就是同一个非叶子结点下的叶子节点，field id都是不一样的，所以不需要通过value区分，只需要通过field id就可以区分。
				TreePointInformation info{
					parser_ids[i],
					now_field_id,
					0,
					now_parser.getNextValueIsNull(now_field_id)
				};
				q.push(info);
			}
			else {
				bool is_null = now_parser.getNextValueIsNull(now_field_id);
				uint8_t field_val = -1;
				if (!is_null) {
					// 获取FieldValue,在非叶子结点，获取的value一定是uint8_t类型的，not_deleted(first)也一定会是true，所以可以直接获取second
					auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
					if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
						field_val = std::get<uint8_t>(field_val_variant);
					}
				}
				TreePointInformation info{
					parser_ids[i],
					now_field_id,
					field_val,
					is_null
				};
				q.push(info);
			}
		}
		while (!q.empty()) {
			vector<size_t> next_to_merge_parser_ids;
			auto info = q.top();
			q.pop();
			child_node_count ++;
			
			auto& now_parser = parsers[info.parser_id_in_parsers];

			// 说明当前已经遍历到叶子节点了
			if (collection_schema->is_leaf[info.field_id]) {
				std::vector<TreePointInformation> same_field_type_and_value_info;
				same_field_type_and_value_info.push_back(info);
				auto now_field_id = info.field_id;
				while (!q.empty() && now_field_id == q.top().field_id) {
					// 这些值，连带info.val，都应该放一起，按照file文件id找文件id最大的当正确最新值写入新的sstable中
					same_field_type_and_value_info.push_back(q.top());
					q.pop();
				}
				// 按照file_ids找文件id最大的当正确最新值写入新的sstable中
				idx_t max_file_id = file_ids[same_field_type_and_value_info[0].parser_id_in_parsers];
				size_t max_file_id_index = 0;
				for (size_t i = 1; i < same_field_type_and_value_info.size(); i++) {
					if (!same_field_type_and_value_info[i].is_null && file_ids[same_field_type_and_value_info[i].parser_id_in_parsers] > max_file_id) {
						max_file_id = file_ids[same_field_type_and_value_info[i].parser_id_in_parsers];
						max_file_id_index = i;
					}
				}
				for (size_t i = 0; i < same_field_type_and_value_info.size(); i++) {
					auto now_info = same_field_type_and_value_info[i];
					if (i == max_file_id_index) {
						if (!now_info.is_null) {
							columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							columnar_data_is_deleted[now_info.field_id].push_back(false);
							auto [not_deleted, field_val] = getNextFieldValue(parsers[now_info.parser_id_in_parsers], now_info.field_id, collection_schema->fields[now_info.field_id].type, time);
							field_value_list[now_info.field_id].push_back(std::make_pair(not_deleted, field_val));
							sstable_size += getFieldValueSize(field_val) + (collection_schema->is_update_field[now_info.field_id] ? sizeof(time_t) : 0);
							null_mask_list[now_info.field_id].push_back(true);
						}
						else {
							null_mask_list[now_info.field_id].push_back(false);
						}
						new_sstable_doc_tree_structure.push_back(0);
						new_sstable_doc_metadata.push_back(std::make_pair(now_info.field_id, columnar_data_counts[now_info.field_id]));
						sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
						fa_point_list.push_back(new_sstable_doc_tree_structure_size); // 这个节点是新加入的节点，所以父节点就是new_sstable_doc_tree_structure_size
						find_lca(now_info.field_id, new_sstable_doc_metadata.size() - 1);
						columnar_data_counts[now_info.field_id]++;
					}
					else {
						if (!now_info.is_null) {
							columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							columnar_data_is_deleted[now_info.field_id].push_back(true);
						}
					}
				}

				for (auto& info : same_field_type_and_value_info) {
					auto& now_parser = parsers[info.parser_id_in_parsers];
					now_parser.incrementAndGetNowDocTreeStructureIndex(); // 树结构指示的当前节点已经处理完了，所以到达下一个节点
					counts[info.parser_id_in_parsers] --; // 计数器减一，如果减到0，则说明当前递归下的这个parser的所有孩子节点都已经处理完了
					if(counts[info.parser_id_in_parsers] == 0) {
						continue;
					}
					auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;
					if (collection_schema->is_leaf[now_field_id]) {
						// 如果是叶子节点，就可以暂时不读Field Value值，因为归并的时候就可以不用区分了，非叶子节点可能会存在field id一样，但是value值不一样的，代表不同的group；
						// 但是叶子节点，就不会存在这种情况，因为保证叶子节点是唯一的，也就是同一个非叶子结点下的叶子节点，field id都是不一样的，所以不需要通过value区分，只需要通过field id就可以区分。
						TreePointInformation info{
							info.parser_id_in_parsers,
							now_field_id,
							0,
							now_parser.getNextValueIsNull(now_field_id)
						};
						q.push(info);
					}
					else {
						bool is_null = now_parser.getNextValueIsNull(now_field_id);
						uint8_t field_val = -1;
						if (!is_null) {
							// 获取FieldValue,在非叶子结点，获取的value一定是uint8_t类型的，not_deleted(first)也一定会是true，所以可以直接获取second
							auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
							if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
								field_val = std::get<uint8_t>(field_val_variant);
							}
						}
						TreePointInformation info{
							info.parser_id_in_parsers,
							now_field_id,
							field_val,
							is_null
						};
						q.push(info);
					}	
				}
			}
			else { // 当前是非叶子节点,需要进行递归
				next_to_merge_parser_ids.push_back(info.parser_id_in_parsers);
				if (!info.is_null) {
					columnar_data_correspond_parser_id_list[info.field_id].push_back(info.parser_id_in_parsers);
					columnar_data_is_deleted[info.field_id].push_back(false);
					null_mask_list[info.field_id].push_back(true);
					sstable_size += sizeof(uint8_t) + (collection_schema->is_update_field[info.field_id] ? sizeof(time_t) : 0);
					field_value_list[info.field_id].push_back(std::make_pair(true, FieldValue(static_cast<uint8_t>(info.not_leaf_value))));
				}
				else {
					null_mask_list[info.field_id].push_back(false);
				}
				new_sstable_doc_metadata.push_back(std::make_pair(info.field_id, columnar_data_counts[info.field_id]));
				sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
				fa_point_list.push_back(new_sstable_doc_tree_structure_size); // 这个节点是新加入的节点，所以父节点就是new_sstable_doc_tree_structure_size
				find_lca(info.field_id, new_sstable_doc_metadata.size() - 1);
				columnar_data_counts[info.field_id]++; // 只要columnar_data_is_deleted这里不为false，就可以++，因为这里代表有新的列存数据需要写入新的sstable中

				while (!q.empty() && info.field_id == q.top().field_id && info.not_leaf_value == q.top().not_leaf_value) {
					next_to_merge_parser_ids.push_back(q.top().parser_id_in_parsers);
					if (!q.top().is_null) {
						columnar_data_correspond_parser_id_list[q.top().field_id].push_back(q.top().parser_id_in_parsers);
						columnar_data_is_deleted[q.top().field_id].push_back(true);
					}
					q.pop();
				}
				merging_tree(parsers, file_ids, next_to_merge_parser_ids, time);
				for (auto& parser_id : next_to_merge_parser_ids) {
					auto& now_parser = parsers[parser_id];
					counts[parser_id] --; // 计数器减一，如果减到0，则说明当前递归下的这个parser的所有孩子节点都已经处理完了
					if(counts[parser_id] == 0) {
						continue;
					}
					auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;
					if (collection_schema->is_leaf[now_field_id]) {
						// 如果是叶子节点，就可以暂时不读Field Value值，因为归并的时候就可以不用区分了，非叶子节点可能会存在field id一样，但是value值不一样的，代表不同的group；
						// 但是叶子节点，就不会存在这种情况，因为保证叶子节点是唯一的，也就是同一个非叶子结点下的叶子节点，field id都是不一样的，所以不需要通过value区分，只需要通过field id就可以区分。
						TreePointInformation info{
							parser_id,
							now_field_id,
							0,
							now_parser.getNextValueIsNull(now_field_id)
						};
						q.push(info);
					}
					else {
						bool is_null = now_parser.getNextValueIsNull(now_field_id);
						uint8_t field_val = -1;
						if (!is_null) {
							// 获取FieldValue,在非叶子结点，获取的value一定是uint8_t类型的，not_deleted(first)也一定会是true，所以可以直接获取second
							auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
							if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
								field_val = std::get<uint8_t>(field_val_variant);
							}
						}
						TreePointInformation info{
							parser_id,
							now_field_id,
							field_val,
							is_null
						};
						q.push(info);
					}	
				}
			}
		}
		new_sstable_doc_tree_structure[new_sstable_doc_tree_structure_size] = child_node_count; // 之前是占位的0，现在改成正确值
	}

	// 当前遍历到了node_idx节点，是field_id类型的字段，需要找这个节点与之前相同字段类型的节点的LCA
	void FileManager::find_lca(field_type_t field_id, size_t node_idx) {
		// 边界检查
		if (field_id >= collection_schema->fields.size() ||
			node_idx >= fa_point_list.size()) {
			return;  // 越界，直接返回
		}

		if (collection_schema->is_leaf[field_id]) { // 如果是叶子节点
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) { // 如果之前没有这个字段类型，说明上个此字段类型在前面的其他json串中
				lca_list[field_id].push_back(0);
			} else {
				size_t l = prev_same_field_type_pos_in_json_pool[field_id];
				size_t r = node_idx;
				uint8_t tree_high = collection_schema->high[field_id];

				// 边界检查
				if (l >= fa_point_list.size() || r >= fa_point_list.size()) {
					lca_list[field_id].push_back(0);
					prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
					return;
				}

				l = fa_point_list[l];
				r = fa_point_list[r];
				tree_high--;
				if (l == r) {
					lca_list[field_id].push_back(tree_high);
				} else if (dp.find((l << 16) + r) == dp.end()) {
					auto x = (l << 16) + r;
					while(fa_point_list[l] != fa_point_list[r]){
						l =	fa_point_list[l];
						r = fa_point_list[r];
						tree_high--;
					}
					dp[x] = tree_high;
					lca_list[field_id].push_back(tree_high);
				} else {
					lca_list[field_id].push_back(dp[(l << 16) + r]);
				}
			}
			prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
		} else { // 如果是非叶子节点
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) {
				lca_list[field_id].push_back(0);
			} else {
				size_t l = prev_same_field_type_pos_in_json_pool[field_id];
				size_t r = node_idx;
				uint8_t tree_high = collection_schema->high[field_id];

				// 边界检查
				if (l >= fa_point_list.size() || r >= fa_point_list.size()) {
					lca_list[field_id].push_back(0);
					prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
					return;
				}

				l = fa_point_list[l];
				r = fa_point_list[r];
				tree_high --;
				if (dp.find((l << 16) + r) == dp.end()) {
					while(fa_point_list[l] != fa_point_list[r]){
						l =	fa_point_list[l];
						r = fa_point_list[r];
						tree_high--;
					}
					dp[(prev_same_field_type_pos_in_json_pool[field_id] << 16) + node_idx] = tree_high;
					lca_list[field_id].push_back(tree_high);
				} else {
					lca_list[field_id].push_back(dp[(l << 16) + r]);
				}
			}
			prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
		}
	}

	std::pair<bool, FieldValue> FileManager::getNextFieldValue(DocumentSSTableParser& parser, field_type_t field_id, FieldType field_type, time_t time) {
		switch (field_type) {
			case FieldType::INT32:
				return parser.getNextFieldValue<int32_t>(field_id, time);
			case FieldType::INT64:
				return parser.getNextFieldValue<int64_t>(field_id, time);
			case FieldType::DOUBLE:
				return parser.getNextFieldValue<double>(field_id, time);
			case FieldType::BOOL:
				return parser.getNextFieldValue<bool>(field_id, time);
			case FieldType::UINT8:
				return parser.getNextFieldValue<uint8_t>(field_id, time);	
			case FieldType::TIMESTAMP:
				return parser.getNextFieldValue<int64_t>(field_id, time);
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY:
				return parser.getNextFieldValue<std::string>(field_id, time);
			case FieldType::NIL:
			default:
				return std::make_pair(false, FieldValue{});
		}
	}
	

	idx_t FileManager::GetFileID(
		collection_id_t collection_id, idx_t level)
	{
		if (FileNumList.size() <= collection_id)
			FileNumList.resize(collection_id + 1);
		if (FileNumList[collection_id].size() <= level)
			FileNumList[collection_id].resize(level + 1, 0);
		return FileNumList[collection_id][level]++;
	}

	// ==================== MergeMemtableWithLevel0 实现 ====================
	// 将Shard（memtable）与Level 0的SSTable合并
	// 完全复用MergeSSTable的逻辑，只是用ShardParser适配器替换SSTable parser
	VersionEdit* FileManager::MergeMemtableWithLevel0(Compaction& compaction)
	{
		// 获取合并锁，防止多个线程同时修改成员变量
		std::lock_guard<std::mutex> lock(MergeMutex);

		VersionEdit* edit = new VersionEdit();
		// 从collection获取schema
		auto collection = db->collection_manager->get_collection(compaction.label_id);
		if (!collection || !collection->schema) {
			throw std::runtime_error("Collection or schema not found for collection_id: " + std::to_string(compaction.label_id));
		}
		doc_id_t doc_id_b = MAXDOCID;
		doc_id_t doc_id_e;
		for (auto file : compaction.original_file_list) {
			if (file->doc_id_b < doc_id_b) {
				doc_id_b = file->doc_id_b;
			}
		}
		doc_id_b = min(doc_id_b, compaction.Persistence->doc_id_b);
		collection_schema = collection->schema;
		std::shared_ptr<FileWriter> file_writer;
		DocumentSSTableBuilder* sst_builder = nullptr;
		FileMetaData* temp_file_metadata = nullptr;
		doc_offset_t now_doc_offset = 0;
		// 初始化lambda（完全复用MergeSSTable的逻辑）
		auto init_when_create_new_sstable = [&]() {
			columnar_data_correspond_parser_id_list.clear();
			columnar_data_is_deleted.clear();
			columnar_data_counts.clear();
			field_value_list.clear();
			columnar_data_correspond_parser_id_list.resize(collection_schema->fields.size());
			columnar_data_is_deleted.resize(collection_schema->fields.size());
			columnar_data_counts.resize(collection_schema->fields.size(), 0);
			field_value_list.resize(collection_schema->fields.size());
			lca_list.clear();
			lca_list.resize(collection_schema->fields.size());
			null_mask_list.clear();
			null_mask_list.resize(collection_schema->fields.size());
			sstable_size = 0;
			auto label_id = compaction.label_id;
			auto file_id = GetFileID(label_id, compaction.target_level);
			temp_file_metadata = new FileMetaData(label_id,
				compaction.target_level, doc_id_b,
				file_id, collection->name);
			std::string file_name = temp_file_metadata->file_name;
			file_writer = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
			sst_builder = new DocumentSSTableBuilder(file_writer, db->options);
			sst_builder->SetSchema(collection_schema);

			// 记录当前的doc_offset，doc_offset就是归并了一些doc之后，这些doc的tree_structure的offset（tree_structure是个三元组的列表，doc_offset就是这些三元组的个数之和）
			now_doc_offset = 0;
		};

		auto gen_sstable_file = [&]() {
			sst_builder->columnar_data_offset = sst_builder->getCurrentFileOffset();

			// 写入列存数据
			for (field_type_t field_id = 0; field_id < columnar_data_correspond_parser_id_list.size(); field_id++) {
				uint16_t field_count = 0;
				uint64_t field_data_len = 0;

				size_t cnt = 0;
				// 判断是否是变长字段
				bool is_variable_length_data = (collection_schema->fields[field_id].type == FieldType::STRING)
				|| (collection_schema->fields[field_id].type == FieldType::ARRAY)
				|| (collection_schema->fields[field_id].type == FieldType::BINARY);

				// 记录变长数据的offset，这个长度跟落盘次数是一致的，需要考虑删除标记的长度，因为删除标记（如果有）和data部分是一起落盘的
				std::vector<sstable_offset_t> variable_length_data_offsets;
				sstable_offset_t now_variable_length_data_offset = 0;
				auto field_value_list_iter = field_value_list[field_id].begin();
				for (size_t j = 0; j < columnar_data_correspond_parser_id_list[field_id].size(); j++) {
					if (columnar_data_is_deleted[field_id][j]) {
						continue;
					}
					auto parser_id = columnar_data_correspond_parser_id_list[field_id][j];
					auto [not_deleted, field_val] = *field_value_list_iter;
					field_value_list_iter++;

					if (collection_schema->is_update_field[field_id]) { // 如果是更新字段，落盘的时候需要考虑删除标记
						// 找到第一个为true的null掩码，此时这个掩码和当前getNextFieldValue获取的field_val的值是相匹配的，如果这个值因为删除标记需要删除的话，就直接变为null，所以需要改这个null_mask_list
						while (!null_mask_list[field_id][cnt]) {
							cnt++;
						}
						if (not_deleted) { // 如果没有被打上删除标记，就正常落盘
							// 将variant转换为string
							std::string field_val_str = serializeFieldValue(field_val);
							sst_builder->writeSingelFieldValue(field_id, field_val_str);
							field_count ++;
							field_data_len += field_val_str.size() + sizeof(time_t);
							if (is_variable_length_data) {
								now_variable_length_data_offset += field_val_str.size() + sizeof(time_t);
							}
						}
						else { // 如果被打上删除标记，就只落盘null掩码，相当于变为null了
							null_mask_list[field_id][cnt] = false;
						}
						cnt++;
					}
					else { // 如果是非更新字段，落盘的时候不需要考虑删除标记，getFieldValue获取的second就是field_val,first一定是true
						// 将variant转换为string
						std::string field_val_str = serializeFieldValue(field_val);
						sst_builder->writeSingelFieldValue(field_id, field_val_str);
						field_count ++;
						field_data_len += field_val_str.size();
						if (is_variable_length_data) {
							now_variable_length_data_offset += field_val_str.size();
						}
					}
					if (is_variable_length_data) {
						variable_length_data_offsets.push_back(now_variable_length_data_offset);
					}
				}
				// 如果是变长字段，落盘变长数据的offset列表；定长字段无offset，所以直接不用管定长字段
				if (is_variable_length_data) {
					sst_builder->writeVariableLengthDataOffsetList(field_id, variable_length_data_offsets);
				}

				// 落盘null掩码
				sst_builder->writeNullMaskList(field_id, null_mask_list[field_id]);

				// 落盘mask
				sst_builder->writeMaskList(field_id, lca_list[field_id]);

				sst_builder->field_type_count.push_back(field_count);
				sst_builder->field_data_len.push_back(field_data_len);
				sst_builder->field_type_include_null_count.push_back(null_mask_list[field_id].size());
				sst_builder->field_type_offset_list.push_back(sst_builder->getCurrentFileOffset() - sst_builder->columnar_data_offset);
			}
			sst_builder->doc_msg_list_offset = sst_builder->getCurrentFileOffset();
			// 落盘doc_id_list和doc_offset_list
			sst_builder->writeDocIdLists();

			sst_builder->columnar_data_offset_list_offset = sst_builder->getCurrentFileOffset();
			// 落盘列存数据的offset_list
			sst_builder->writeRow(sst_builder->buildColumnarDataOffsetListRow());
			// 在文件最后写入各行的offset和doc_count
			sst_builder->doc_count = sst_builder->doc_id_list.size();
			sst_builder->writeOffsetsAtEnd();

			// 落盘文件信息
			file_writer->flush();

			// 整理整个新的sstable的文件信息
			// 暂时用不到布隆过滤器，先不管
			temp_file_metadata->filter = nullptr;
			// temp_file_metadata->filter = sst_builder->GetSSTableDocBitmap(); //获取布隆过滤器filter
			delete sst_builder;
			temp_file_metadata->file_size = file_writer->file_size();

			edit->EditFileList.push_back(std::move(*temp_file_metadata));
		};
		init_when_create_new_sstable();

		size_t original_file_idx = 0;  // original_file_list在parsers中的起始索引

		// 构建parser列表和file_ids
		// parsers只包含SSTable的parser，不包含shard的parser
		std::vector<DocumentSSTableParser> parsers;
		std::vector<int> file_ids;

		// 添加original_file_list的parser（相当于Level 0的文件）
		for (auto& file : compaction.original_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, collection_schema);
			file_ids.push_back(-1);  // original_file_list的file_id = -1
		}

		// Shard parser索引（不在parsers中，单独处理）
		const size_t shard_parser_idx = parsers.size();  // 使用parsers.size()作为shard的索引

		// 创建ShardParser来访问shard的文档
		ShardParser shard_parser(compaction.Persistence, collection_schema);

		std::priority_queue<SingelDocInformation> q;

		// 添加original_file_list的第一个parser的第一个doc
		if(!parsers.empty() && parsers[original_file_idx].getNextDocMsg()) {
			q.push(SingelDocInformation(parsers[original_file_idx].getNowDocId(), original_file_idx));
		}

		// 添加shard的第一个doc
		if (shard_parser.get_first()) {
			q.push(SingelDocInformation(shard_parser.getNowDocId(), shard_parser_idx));
		}

		// LCA的存储结构已经在类成员中定义

		// 归并
		// 归并如果碰到两个或者多个相同的doc_id，进行树归并，树归并时当某个字段在多个相同的doc_id中都存在时则按照file_id最大的doc_id的值为准
		// 如果树归并时多个字段都被删除（删除标记时间戳<compaction.time），则将其置为null，也就是字段值不写入新的sstable中，将null掩码处置为0
		while (!q.empty()) {
			vector<size_t> parser_ids;
			auto doc = q.top();
			parser_ids.push_back(doc.parser_id);
			q.pop();
			while (!q.empty() && doc.doc_id == q.top().doc_id) {
				parser_ids.push_back(q.top().parser_id);
				q.pop();
			}
			// 获取当前parser的当前doc_id对应的树结构，shard不需要获取，因为shard是在内存中的，直接拿就行
			for (auto& parser_id : parser_ids) {
				if (parser_id != shard_parser_idx) {
					parsers[parser_id].getNextDocTreeStructure();
				}
			}
			// 清理单个json的临时变量
			new_sstable_doc_tree_structure.clear();
			new_sstable_doc_metadata.clear();
			fa_point_list.clear();
			prev_same_field_type_pos_in_json_pool.clear();
			prev_same_field_type_pos_in_json_pool.resize(collection_schema->fields.size(), 0);
			dp.clear();

			new_sstable_doc_metadata.push_back(std::make_pair(0, 0)); // 头节点是个虚拟节点，理论上不需要存，但是为了方便不易错以及把 new_sstable_doc_tree_structure 和 new_sstable_doc_metadata 一对一对齐，所以加了个空的当填充物
			fa_point_list.push_back(0); // 同样这个头节点已经没有父节点了，所以直接填0

			// 判断是否包含shard的doc
			bool has_shard_doc = false;
			for (auto pid : parser_ids) {
				if (pid == shard_parser_idx) {
					has_shard_doc = true;
					break;
				}
			}

			if (has_shard_doc) {
				// shard + original_file_list（可能为空）：调用专门的归并函数
				auto entry_parser = shard_parser.get_entry_parser(doc.doc_id);
				merging_tree_with_shard(parsers, file_ids, parser_ids, entry_parser,
					shard_parser_idx, doc.doc_id, compaction.time);
				// 手动删除entry_parser，因为它是由get_entry_parser新分配的
				delete entry_parser;
			}
			else {
				// 只有original_file_list：进行正常的树归并
				merging_tree(parsers, file_ids, parser_ids, compaction.time);
			}

			sst_builder->writeSingelJsonTreeStructure(new_sstable_doc_tree_structure, new_sstable_doc_metadata);

			// 更新当前的doc_offset，以三元组(csr,field_type,field_value_pos_in_columnar_data)来代表一个树节点，doc_offset就是已经归并的树结构的三元组的个数之和
			now_doc_offset += new_sstable_doc_tree_structure.size();

			// 向 sst_builder 中的doc_id_list和doc_offset_list中添加数据
			sst_builder->doc_id_list.push_back(doc.doc_id);
			sst_builder->doc_offset_list.push_back(now_doc_offset);

			// 推进数据源
			for (auto parser_id : parser_ids) {
				if (parser_id == shard_parser_idx) {
					// shard的迭代器 - 获取下一个doc
					if (shard_parser.next()) {
						q.push(SingelDocInformation(shard_parser.getNowDocId(), parser_id));
					}
				}
				else {
					// original_file_list的parser
					if (parsers[parser_id].getNextDocMsg()) {
						q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), parser_id));
					}
					else{
						original_file_idx++;
						if (original_file_idx < file_ids.size()) {
							if (original_file_idx < file_ids.size() && parsers[original_file_idx].getNextDocMsg()) {
								q.push(SingelDocInformation(parsers[original_file_idx].getNowDocId(), original_file_idx));
							}
						}
					}
				}
			}

			if (sstable_size >= db->options->SSTABLE_SIZE_LIMIT) {
				doc_id_e = doc.doc_id;
				gen_sstable_file();
				doc_id_b = q.top().doc_id;
				init_when_create_new_sstable();
			}
		}
		gen_sstable_file();

		// 标记original_file_list中的文件为删除
		for (auto& file : compaction.original_file_list)
		{
			edit->EditFileList.push_back(std::move(*file));
			edit->EditFileList.back().deletion = true;
		}

		return edit;
	}

	// ==================== merging_tree_with_shard 实现 ====================
	// 处理Shard和original_file_list parser的树归并
	// 使用ShardParser适配器，完全复用merging_tree的逻辑
	void FileManager::merging_tree_with_shard(
		vector<DocumentSSTableParser>& parsers,
		vector<int>& file_ids,
		vector<size_t>& parser_ids,
		DocumentEntryParser* entry_parser,
		size_t shard_parser_idx,
		doc_id_t doc_id,
		time_t time)
	{
		if (entry_parser == nullptr) {
			// 如果shard中没有这个doc_id，直接使用original_file_list的数据
			merging_tree(parsers, file_ids, parser_ids, time);
			return;
		}

		entry_parser->getNextDocTreeStructure();

		std::priority_queue<TreePointInformation> q;
		std::vector<uint16_t> counts;
		counts.resize(parsers.size() + 1, 0);  // +1 for shard parser
		uint16_t child_node_count = 0;
		size_t new_sstable_doc_tree_structure_size = new_sstable_doc_tree_structure.size();
		new_sstable_doc_tree_structure.push_back(0);  // 先占个位置

		// 初始化：将所有parser的第一个节点加入优先队列
		for (size_t i = 0; i < parser_ids.size(); i++) {
			size_t parser_id = parser_ids[i];

			if (parser_id == shard_parser_idx) {
				// 处理shard parser
				counts[parser_id] = entry_parser->getCurrentChildCount();
				auto now_field_id = entry_parser->getCurrentFieldId();

				// 边界检查
				if (now_field_id >= collection_schema->fields.size() ||
					now_field_id >= collection_schema->is_leaf.size()) {
					// 跳过无效的field_id
					continue;
				}

				if (collection_schema->is_leaf[now_field_id]) {
					TreePointInformation info{
						parser_id,
						now_field_id,
						0,
						entry_parser->getNextValueIsNull(now_field_id)
					};
					q.push(info);
				} else {
					bool is_null = entry_parser->getNextValueIsNull(now_field_id);
					uint8_t field_val = -1;
					if (!is_null) {
						auto [not_deleted, field_val_uint8] = entry_parser->getNextFieldValue<uint8_t>(now_field_id, time);
						if (not_deleted) {
							field_val = field_val_uint8;
						}
					}
					TreePointInformation info{
						parser_id,
						now_field_id,
						field_val,
						is_null
					};
					q.push(info);
				}
			} else {
				// 处理original_file_list parser
				auto now_parser = parsers[parser_id];
				size_t old_index = now_parser.incrementAndGetNowDocTreeStructureIndex();
				counts[parser_id] = now_parser.getNowDocTreeStructure()[old_index];
				auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;

				if (collection_schema->is_leaf[now_field_id]) {
					TreePointInformation info{
						parser_id,
						now_field_id,
						0,
						now_parser.getNextValueIsNull(now_field_id)
					};
					q.push(info);
				} else {
					bool is_null = now_parser.getNextValueIsNull(now_field_id);
					uint8_t field_val = -1;
					if (!is_null) {
						auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
						if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
							field_val = std::get<uint8_t>(field_val_variant);
						}
					}
					TreePointInformation info{
						parser_id,
						now_field_id,
						field_val,
						is_null
					};
					q.push(info);
				}
			}
		}

		// 主循环：处理优先队列中的节点
		while (!q.empty()) {
			vector<size_t> next_to_merge_parser_ids;
			auto info = q.top();
			q.pop();
			child_node_count++;

			auto is_shard = (info.parser_id_in_parsers == shard_parser_idx);

			// 说明当前已经遍历到叶子节点了
			if (collection_schema->is_leaf[info.field_id]) {
				std::vector<TreePointInformation> same_field_type_and_value_info;
				same_field_type_and_value_info.push_back(info);
				auto now_field_id = info.field_id;

				while (!q.empty() && now_field_id == q.top().field_id) {
					same_field_type_and_value_info.push_back(q.top());
					q.pop();
				}

				// 按照file_ids找文件id最大的当正确最新值
				// shard的file_id = 1，original_file_list的file_id = -1
				idx_t max_file_id = is_shard ? 1 : file_ids[same_field_type_and_value_info[0].parser_id_in_parsers];
				size_t max_file_id_index = 0;

				for (size_t i = 1; i < same_field_type_and_value_info.size(); i++) {
					auto now_info = same_field_type_and_value_info[i];
					auto now_is_shard = (now_info.parser_id_in_parsers == shard_parser_idx);
					auto now_file_id = now_is_shard ? 1 : file_ids[now_info.parser_id_in_parsers];

					if (!now_info.is_null && now_file_id > max_file_id) {
						max_file_id = now_file_id;
						max_file_id_index = i;
					}
				}

				for (size_t i = 0; i < same_field_type_and_value_info.size(); i++) {
					auto now_info = same_field_type_and_value_info[i];
					auto now_is_shard = (now_info.parser_id_in_parsers == shard_parser_idx);

					// 边界检查
					if (now_info.field_id >= collection_schema->fields.size()) {
						continue;  // 跳过无效的field_id
					}

					if (i == max_file_id_index) {
						if (!now_info.is_null) {
							columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							columnar_data_is_deleted[now_info.field_id].push_back(false);

							// 获取字段值
							std::pair<bool, FieldValue> field_val_pair;
							if (now_is_shard) {
								auto [not_deleted, field_val_str] = entry_parser->getNextFieldValue<std::string>(now_info.field_id, time);
								field_val_pair = std::make_pair(not_deleted, FieldValue(field_val_str));
							} else {
								field_val_pair = getNextFieldValue(parsers[now_info.parser_id_in_parsers],
									now_info.field_id, collection_schema->fields[now_info.field_id].type, time);
							}

							field_value_list[now_info.field_id].push_back(field_val_pair);
							sstable_size += getFieldValueSize(field_val_pair.second) +
								(collection_schema->is_update_field[now_info.field_id] ? sizeof(time_t) : 0);
							null_mask_list[now_info.field_id].push_back(true);
						} else {
							null_mask_list[now_info.field_id].push_back(false);
						}

						new_sstable_doc_tree_structure.push_back(0);
						new_sstable_doc_metadata.push_back(std::make_pair(now_info.field_id, columnar_data_counts[now_info.field_id]));
						sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
						fa_point_list.push_back(new_sstable_doc_tree_structure_size);
						find_lca(now_info.field_id, new_sstable_doc_metadata.size() - 1);
						columnar_data_counts[now_info.field_id]++;
					} else {
						if (!now_info.is_null) {
							columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							columnar_data_is_deleted[now_info.field_id].push_back(true);
						}
					}
				}

				// 处理完相同field_id的节点后，继续推进parsers
				for (auto& info : same_field_type_and_value_info) {
					auto info_is_shard = (info.parser_id_in_parsers == shard_parser_idx);
					counts[info.parser_id_in_parsers]--;

					if (counts[info.parser_id_in_parsers] == 0) {
						continue;
					}

					// 获取下一个节点
					if (info_is_shard) {
						entry_parser->incrementTreeIndex();
						auto now_field_id = entry_parser->getCurrentFieldId();

						if (collection_schema->is_leaf[now_field_id]) {
							TreePointInformation next_info{
								info.parser_id_in_parsers,
								now_field_id,
								0,
								entry_parser->getNextValueIsNull(now_field_id)
							};
							q.push(next_info);
						} else {
							bool is_null = entry_parser->getNextValueIsNull(now_field_id);
							uint8_t field_val = -1;
							if (!is_null) {
								auto [not_deleted, field_val_uint8] = entry_parser->getNextFieldValue<uint8_t>(now_field_id, time);
								if (not_deleted) {
									field_val = field_val_uint8;
								}
							}
							TreePointInformation next_info{
								info.parser_id_in_parsers,
								now_field_id,
								field_val,
								is_null
							};
							q.push(next_info);
						}
					} else {
						auto& now_parser = parsers[info.parser_id_in_parsers];
						auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;

						if (collection_schema->is_leaf[now_field_id]) {
							TreePointInformation next_info{
								info.parser_id_in_parsers,
								now_field_id,
								0,
								now_parser.getNextValueIsNull(now_field_id)
							};
							q.push(next_info);
						} else {
							bool is_null = now_parser.getNextValueIsNull(now_field_id);
							uint8_t field_val = -1;
							if (!is_null) {
								auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
								if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
									field_val = std::get<uint8_t>(field_val_variant);
								}
							}
							TreePointInformation next_info{
								info.parser_id_in_parsers,
								now_field_id,
								field_val,
								is_null
							};
							q.push(next_info);
						}
					}
				}
			} else {
				// 当前是非叶子节点，需要进行递归
				next_to_merge_parser_ids.push_back(info.parser_id_in_parsers);

				if (!info.is_null) {
					// 边界检查
					if (info.field_id >= collection_schema->fields.size()) {
						// 跳过无效的field_id
						continue;
					}

					columnar_data_correspond_parser_id_list[info.field_id].push_back(info.parser_id_in_parsers);
					columnar_data_is_deleted[info.field_id].push_back(false);
					null_mask_list[info.field_id].push_back(true);
					sstable_size += sizeof(uint8_t) + (collection_schema->is_update_field[info.field_id] ? sizeof(time_t) : 0);

					// 获取字段值
					if (is_shard) {
						auto [not_deleted, field_val_uint8] = entry_parser->getNextFieldValue<uint8_t>(info.field_id, time);
						if (not_deleted) {
							field_value_list[info.field_id].push_back(std::make_pair(true, FieldValue(field_val_uint8)));
						} else {
							field_value_list[info.field_id].push_back(std::make_pair(true, FieldValue(static_cast<uint8_t>(info.not_leaf_value))));
						}
					} else {
						field_value_list[info.field_id].push_back(std::make_pair(true, FieldValue(static_cast<uint8_t>(info.not_leaf_value))));
					}
				} else {
					null_mask_list[info.field_id].push_back(false);
				}

				new_sstable_doc_metadata.push_back(std::make_pair(info.field_id, columnar_data_counts[info.field_id]));
				sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
				fa_point_list.push_back(new_sstable_doc_tree_structure_size);
				find_lca(info.field_id, new_sstable_doc_metadata.size() - 1);
				columnar_data_counts[info.field_id]++;

				// 收集所有相同field_id和value的节点
				while (!q.empty() && info.field_id == q.top().field_id && info.not_leaf_value == q.top().not_leaf_value) {
					auto next_info = q.top();
					next_to_merge_parser_ids.push_back(next_info.parser_id_in_parsers);

					if (!next_info.is_null) {
						columnar_data_correspond_parser_id_list[next_info.field_id].push_back(next_info.parser_id_in_parsers);
						columnar_data_is_deleted[next_info.field_id].push_back(true);
					}
					q.pop();
				}

				// 递归处理子节点
				merging_tree_with_shard(parsers, file_ids, next_to_merge_parser_ids, entry_parser,
					shard_parser_idx, doc_id, time);

				// 递归返回后，推进parsers
				for (auto& parser_id : next_to_merge_parser_ids) {
					counts[parser_id]--;

					if (counts[parser_id] == 0) {
						continue;
					}

					auto parser_is_shard = (parser_id == shard_parser_idx);

					if (parser_is_shard) {
						entry_parser->incrementTreeIndex();
						auto now_field_id = entry_parser->getCurrentFieldId();

						if (collection_schema->is_leaf[now_field_id]) {
							TreePointInformation next_info{
								parser_id,
								now_field_id,
								0,
								entry_parser->getNextValueIsNull(now_field_id)
							};
							q.push(next_info);
						} else {
							bool is_null = entry_parser->getNextValueIsNull(now_field_id);
							uint8_t field_val = -1;
							if (!is_null) {
								auto [not_deleted, field_val_uint8] = entry_parser->getNextFieldValue<uint8_t>(now_field_id, time);
								if (not_deleted) {
									field_val = field_val_uint8;
								}
							}
							TreePointInformation next_info{
								parser_id,
								now_field_id,
								field_val,
								is_null
							};
							q.push(next_info);
						}
					} else {
						auto& now_parser = parsers[parser_id];
						auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;

						if (collection_schema->is_leaf[now_field_id]) {
							TreePointInformation next_info{
								parser_id,
								now_field_id,
								0,
								now_parser.getNextValueIsNull(now_field_id)
							};
							q.push(next_info);
						} else {
							bool is_null = now_parser.getNextValueIsNull(now_field_id);
							uint8_t field_val = -1;
							if (!is_null) {
								auto [not_deleted, field_val_variant] = getNextFieldValue(now_parser, now_field_id, FieldType::UINT8, time);
								if (not_deleted && std::holds_alternative<uint8_t>(field_val_variant)) {
									field_val = std::get<uint8_t>(field_val_variant);
								}
							}
							TreePointInformation next_info{
								parser_id,
								now_field_id,
								field_val,
								is_null
							};
							q.push(next_info);
						}
					}
				}
			}
		}

		new_sstable_doc_tree_structure[new_sstable_doc_tree_structure_size] = child_node_count;
	}
}