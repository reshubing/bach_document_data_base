#include "BLEND/sstable/FileManager.h"
#include "BLEND/db/DB.h"
#include "BLEND/memory/DocumentEntry.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include <variant>
#include <queue>
#include <vector>
#include <memory>
#include <limits>
#include <iostream>  // 关闭诊断日志
#include <unistd.h>  // unlink：关闭时清理被中止归并的半成品 SSTable 文件

namespace BLEND {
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

		VersionEdit* edit = new VersionEdit();
		// 从collection获取schema
		auto collection = db->collection_manager->get_collection(compaction.label_id);
		if (!collection || !collection->schema) {
			throw std::runtime_error("Collection or schema not found for collection_id: " + std::to_string(compaction.label_id));
		}
		const bool debug_compaction_identity = std::getenv("BLEND_DEBUG_COMPACTION_IDENTITY") != nullptr;
		auto check_compaction_identity = [&](const Compaction& c, doc_id_t output_doc_id, const char* stage) {
			if (!debug_compaction_identity) return;
			static std::atomic<uint64_t> debug_samples{0};
			int64_t actual_cid = 0;
			bool found = false;
			for (size_t ni = 1; ni < c.new_sstable_doc_metadata.size() && ni < c.new_sstable_doc_tree_structure.size(); ++ni) {
				if (c.new_sstable_doc_metadata[ni].first != 0 || c.new_sstable_doc_tree_structure[ni] != 0) continue;
				auto pos = c.new_sstable_doc_metadata[ni].second;
				if (pos == std::numeric_limits<field_value_pos_in_columnar_data_t>::max() || pos >= c.field_value_list[0].size()) break;
				const auto& value = c.field_value_list[0][pos].second;
				if (auto p = std::get_if<int64_t>(&value)) { actual_cid = *p; found = true; }
				break;
			}
			doc_id_t indexed_doc = found ? collection->find_doc_id_by_primary_key(std::to_string(actual_cid)) : 0;
			if (debug_samples.fetch_add(1, std::memory_order_relaxed) < 10 || !found || indexed_doc != output_doc_id)
				std::cerr << "[compaction-identity] stage=" << stage << " doc=" << output_doc_id
					<< " c_id=" << (found ? std::to_string(actual_cid) : "null")
					<< " index_doc=" << indexed_doc << "\n";
		};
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
	// 不再强制 doc_id 桶对齐：SSTable 仅按 128MB 大小切分，每个 SSTable 的
	// doc_id 范围由实际归并的文档决定（不强制对齐到桶边界）。VersionIterator
	// 改为基于 [doc_id_b, doc_id_e] 范围覆盖定位，无需桶对齐。
	doc_id_t last_doc_id = doc_id_b;                     // 当前文件已写入的最后一个 doc_id
		compaction.collection_schema = collection->schema;
		std::shared_ptr<FileWriter> file_writer;
		DocumentSSTableBuilder* sst_builder = nullptr;
		FileMetaData* temp_file_metadata = nullptr;
		doc_offset_t now_doc_offset = 0;
		// 初始化
		auto init_when_create_new_sstable = [&]() {
			// Clear and shrink to release memory back to the system
			for (auto& vec : compaction.columnar_data_correspond_parser_id_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.columnar_data_is_deleted) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.field_value_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.lca_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.null_mask_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			compaction.columnar_data_correspond_parser_id_list.clear();
			compaction.columnar_data_is_deleted.clear();
			compaction.columnar_data_counts.clear();
			compaction.field_value_list.clear();
			compaction.columnar_data_correspond_parser_id_list.resize(compaction.collection_schema->fields.size());
			compaction.columnar_data_is_deleted.resize(compaction.collection_schema->fields.size());
			compaction.columnar_data_counts.resize(compaction.collection_schema->fields.size(), 0);
			compaction.field_value_list.resize(compaction.collection_schema->fields.size());
			compaction.lca_list.clear();
			compaction.lca_list.resize(compaction.collection_schema->fields.size());
			compaction.null_mask_list.clear();
			compaction.null_mask_list.resize(compaction.collection_schema->fields.size());
			compaction.sstable_size = 0;
			auto label_id = compaction.label_id;
			auto file_id = GetFileID(label_id, compaction.target_level);
			temp_file_metadata = new FileMetaData(label_id,
				compaction.target_level, doc_id_b,
				file_id, collection->name);
			std::string file_name = temp_file_metadata->file_name;
			file_writer = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
			sst_builder = new DocumentSSTableBuilder(file_writer, db->options);
			sst_builder->SetSchema(compaction.collection_schema);

			// 记录当前的doc_offset，doc_offset就是归并了一些doc之后，这些doc的tree_structure的offset（tree_structure是个三元组的列表，doc_offset就是这些三元组的个数之和）
			now_doc_offset = 0;
		};
		auto gen_sstable_file = [&]() {
			// 注意：SetSchema() 会把这 4 个元数据数组 resize 成 N 个 0，
			// 而本函数全程用 push_back 重建它们；若不先清空，写出的 part4
			// 会读到 SetSchema 预填的 0（count/len 全为 0），导致读取侧错乱。
			sst_builder->field_type_count.clear();
			sst_builder->field_data_len.clear();
			sst_builder->field_type_include_null_count.clear();
			sst_builder->field_type_offset_list.clear();

			sst_builder->columnar_data_offset = sst_builder->getCurrentFileOffset();
			
			// 写入列存数据
			for (field_type_t field_id = 0; field_id < compaction.columnar_data_correspond_parser_id_list.size(); field_id++) {
				// 非叶子字段无列存数据。LCA 节点不会出现 null，故不再落盘 null_mask，
				// 只写 to_root(k=1) mask（文档边界），供 get_kth_mask_for_field_id 定位 bitmap_lca 区段。
				if (!compaction.collection_schema->is_leaf[field_id]) {
					// include_null_count 仍表示该字段的节点数(= mask 位数)，须在 writeMaskList 之前取，
					// 因为 writeMaskList 会向 lca_list push_back 一个哨兵 0。
					size_t lca_node_count = compaction.lca_list[field_id].size();
					sst_builder->writeMaskList(field_id, compaction.lca_list[field_id]);
					sst_builder->field_type_count.push_back(0);
					sst_builder->field_data_len.push_back(0);
					sst_builder->field_type_include_null_count.push_back(lca_node_count);
					sst_builder->field_type_offset_list.push_back(sst_builder->getCurrentFileOffset() - sst_builder->columnar_data_offset);
					continue;
				}

				// field_count 记录该叶子字段的非 null 值个数（= field_type_count）。
				// 必须用 uint32：单个 SSTable 内高基数叶子字段（如 L3 的 ol_quantity）的值个数
				// 会远超 65535，若用 uint16 则回绕，导致 field_type_count 偏小，进而 seed 位图长度、
				// 非 null 紧凑位图长度、变长 offset 表读取均与 mask/null_mask（用 include_null_count）
				// 错位，跨层查询结果整体错乱。
				uint32_t field_count = 0;
				uint64_t field_data_len = 0;

				size_t cnt = 0;
				// 判断是否是变长字段
				bool is_variable_length_data = (compaction.collection_schema->fields[field_id].type == FieldType::STRING) 
				|| (compaction.collection_schema->fields[field_id].type == FieldType::ARRAY)
				|| (compaction.collection_schema->fields[field_id].type == FieldType::BINARY);

				// 记录变长数据的offset，这个长度跟落盘次数是一致的，需要考虑删除标记的长度，因为删除标记（如果有）和data部分是一起落盘的
				std::vector<sstable_offset_t> variable_length_data_offsets;
				sstable_offset_t now_variable_length_data_offset = 0;
				auto field_value_list_iter = compaction.field_value_list[field_id].begin();
				for (size_t j = 0; j < compaction.columnar_data_correspond_parser_id_list[field_id].size(); j++) {
					if (compaction.columnar_data_is_deleted[field_id][j]) {
						continue;
					}
					auto parser_id = compaction.columnar_data_correspond_parser_id_list[field_id][j];
					// auto [not_deleted, field_val] = getNextFieldValue(parsers[parser_id], field_id, compaction.collection_schema->fields[field_id].type, compaction.time);
					auto [not_deleted, field_val] = *field_value_list_iter;
					field_value_list_iter++;

					if (true) { // 如果是更新字段，落盘的时候需要考虑删除标记
						// 找到第一个为true的null掩码，此时这个掩码和当前getNextFieldValue获取的field_val的值是相匹配的，如果这个值因为删除标记需要删除的话，就直接变为null，所以需要改这个compaction.null_mask_list
						while (!compaction.null_mask_list[field_id][cnt]) {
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
							compaction.null_mask_list[field_id][cnt] = false;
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
				sst_builder->writeNullMaskList(field_id, compaction.null_mask_list[field_id]);

				// 落盘mask
				sst_builder->writeMaskList(field_id, compaction.lca_list[field_id]);

				sst_builder->field_type_count.push_back(field_count);
				sst_builder->field_data_len.push_back(field_data_len);
				sst_builder->field_type_include_null_count.push_back(compaction.null_mask_list[field_id].size());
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
			if (std::getenv("BLEND_DEBUG_COMPACTION_ROUNDTRIP")) {
				DocumentSSTableParser verify_parser(db->ReaderCaches->find(temp_file_metadata), db->options, collection->schema);
				size_t checked = 0;
				while (checked < verify_parser.getDocCount() && verify_parser.getNextDocMsg()) {
					doc_id_t verify_doc = verify_parser.getNowDocId();
					if (!verify_parser.getNextDocTreeStructure()) { ++checked; continue; }
					const auto& verify_md = verify_parser.getNowDocMetadata();
					const auto& verify_dfs = verify_parser.getNowDocTreeStructure();
					bool found = false;
					int64_t verify_cid = 0;
					for (size_t ni = 1; ni < verify_md.size() && ni < verify_dfs.size(); ++ni) {
						if (verify_md[ni].first != 0 || verify_dfs[ni] != 0) continue;
						auto pos = verify_md[ni].second;
						if (pos != std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) {
							auto value = verify_parser.getSpecialPositionFieldValue<int64_t>(0, pos, MAXTIME);
							if (value.first) { verify_cid = value.second; found = true; }
						}
						break;
					}
					doc_id_t indexed = found ? collection->find_doc_id_by_primary_key(std::to_string(verify_cid)) : 0;
					if (!found || indexed != verify_doc)
						std::cerr << "[compaction-roundtrip] stage=MergeSSTable file=" << temp_file_metadata->file_name
							<< " doc=" << verify_doc << " c_id=" << (found ? std::to_string(verify_cid) : "null")
							<< " index_doc=" << indexed << '\n';
					++checked;
				}
			}

			// 整理整个新的sstable的文件信息
			temp_file_metadata->doc_id_e = doc_id_e;
			// 暂时用不到布隆过滤器，先不管
			temp_file_metadata->filter = nullptr;
			// temp_file_metadata->filter = sst_builder->GetSSTableDocBitmap(); //获取布隆过滤器filter
			delete sst_builder;
			temp_file_metadata->file_size = file_writer->file_size();

			edit->EditFileList.push_back(std::move(*temp_file_metadata));
			delete temp_file_metadata;
			temp_file_metadata = nullptr;
		};

		// flush_current_file：结束当前文件并以 new_doc_id_b 开启新文件。
		// 若当前文件为空（无 doc），则直接丢弃，避免生成空文件。
		auto flush_current_file = [&](doc_id_t new_doc_id_b) {
			if (!sst_builder->doc_id_list.empty()) {
				doc_id_e = last_doc_id;
				gen_sstable_file();
			}
			else {
				delete sst_builder;
				delete temp_file_metadata;
				temp_file_metadata = nullptr;
			}
			doc_id_b = new_doc_id_b;
			init_when_create_new_sstable();
		};

		init_when_create_new_sstable();

		std::vector<DocumentSSTableParser> parsers;
		std::vector<int> file_ids;
		for (auto& file : compaction.merge_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, compaction.collection_schema);
			file_ids.push_back(1);
		}
		for (auto& file : compaction.original_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, compaction.collection_schema);
				file_ids.push_back(-1);
			}
		if (std::getenv("BLEND_DEBUG_COMPACTION_PARSERS") && compaction.target_level >= 2) {
			std::cerr << "[compaction-debug] target_level=" << compaction.target_level
				<< " merge_files=" << compaction.merge_file_list.size()
				<< " original_files=" << compaction.original_file_list.size()
				<< " parsers=" << parsers.size() << "\n";
		}

		// 真正的 k 路归并：初始把所有源文件（merge_file_list + original_file_list）
		// 的第一个 doc 全部入队。L0 文件 doc_id 区间高度重叠，必须让所有文件同时参与
		// 归并，才能保证 doc_id 全局单调、相同 doc_id 汇聚到队顶被正确合并去重、
		// 桶对齐永不回退。切勿用「读完一个文件再顺序激活下一个」的退化写法。
		std::priority_queue<SingelDocInformation> q;
		for (size_t i = 0; i < parsers.size(); ++i) {
			if (parsers[i].getNextDocMsg()) {
				q.push(SingelDocInformation(parsers[i].getNowDocId(), i));
			}
		}
		
		// LCA的存储结构已经在类成员中定义

		// 归并
		// 归并如果碰到两个或者多个相同的doc_id，进行树归并，树归并时当某个字段在多个相同的doc_id中都存在时则按照file_id最大的doc_id的值为准
		// 如果树归并时多个字段都被删除（删除标记时间戳<compaction.time），则将其置为null，也就是字段值不写入新的sstable中，将null掩码处置为0
		while (!q.empty()) {
			// 协作式取消：DB 关闭时尽快中止在途归并，清理半成品文件后返回 NULL，
			// 让析构的 join 快速返回，避免被一次巨型归并长时间阻塞。
			if (db->close.load(std::memory_order_relaxed)) {
				std::cerr << "[MergeSSTable] cooperative abort hit" << std::endl;
				if (sst_builder != nullptr) { delete sst_builder; sst_builder = nullptr; }
				if (temp_file_metadata != nullptr) {
					unlink((db->options->STORAGE_DIR + "/" + temp_file_metadata->file_name).c_str());
					delete temp_file_metadata; temp_file_metadata = nullptr;
				}
				delete edit;
				return nullptr;
			}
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

			// ==== doc 级墓碑合并（复用 file_id 层级新旧序）====
			// 对同一 doc_id 的所有来源，按 (file_id, delete_ts) 选出最新来源：
			//   file_id 大者更新（merge_file_list=1 比 original_file_list=-1 新）；
			//   同 file_id 时删除标记时间戳大者更新（墓碑覆盖数据）。
			// 若最新来源是墓碑 -> 输出 doc 级墓碑（空树），跳过树归并；
			// 否则剔除所有墓碑来源后再归并（墓碑树为空，若传入 merging_tree 会越界）。
			bool doc_is_tombstone = false;
			time_t doc_tomb_ts = 0;
			{
				int best_fid = std::numeric_limits<int>::min();
				time_t best_ts = 0;
				for (auto pid : parser_ids) {
					int fid = file_ids[pid];
					time_t dts = parsers[pid].getNowDocDeleteTs();
					if (fid > best_fid || (fid == best_fid && dts > best_ts)) {
						best_fid = fid;
						best_ts = dts;
					}
				}
				if (best_ts > 0) { doc_is_tombstone = true; doc_tomb_ts = best_ts; }
			}

			// 清理单个json的临时变量
			compaction.new_sstable_doc_tree_structure.clear();
			compaction.new_sstable_doc_metadata.clear();
			compaction.fa_point_list.clear();
			compaction.prev_same_field_type_pos_in_json_pool.clear();
			compaction.prev_same_field_type_pos_in_json_pool.resize(compaction.collection_schema->fields.size(), 0);
			compaction.dp.clear();
			
			compaction.new_sstable_doc_metadata.push_back(std::make_pair(0, 0)); // 头节点是个虚拟节点，理论上不需要存，但是为了方便不易错以及把 compaction.new_sstable_doc_tree_structure 和 compaction.new_sstable_doc_metadata 一对一对齐，所以加了个空的当填充物
			compaction.fa_point_list.push_back(0); // 同样这个头节点已经没有父节点了，所以直接填0
			if (!doc_is_tombstone) {
				// 剔除墓碑来源（其树为空，传入 merging_tree 会导致空 vector 越界）
				std::vector<size_t> active_ids;
				active_ids.reserve(parser_ids.size());
				for (auto pid : parser_ids) {
					if (parsers[pid].getNowDocDeleteTs() == 0) active_ids.push_back(pid);
				}
				merging_tree(compaction, parsers, file_ids, active_ids, compaction.time);
			}
			// merging_tree 可能因关闭而提前解栈返回，此时树结构/元数据为半成品，
			// 不能写入；直接回到外循环顶部由 close 检查丢弃半成品文件。
			if (db->close.load(std::memory_order_relaxed)) continue;
			sst_builder->writeSingelJsonTreeStructure(compaction.new_sstable_doc_tree_structure, compaction.new_sstable_doc_metadata);
			check_compaction_identity(compaction, doc.doc_id, "MergeSSTable");
			
			// 更新当前的doc_offset，以三元组(dfs,field_type,field_value_pos_in_columnar_data)来代表一个树节点，doc_offset就是已经归并的树结构的三元组的个数之和
			now_doc_offset += compaction.new_sstable_doc_tree_structure.size();

			// 向 sst_builder 中的doc_id_list和doc_offset_list中添加数据
			sst_builder->doc_id_list.push_back(doc.doc_id);
			sst_builder->doc_offset_list.push_back(now_doc_offset);
			sst_builder->doc_delete_ts_list.push_back(doc_tomb_ts); // doc 级墓碑时间戳（0 表示存活）
			last_doc_id = doc.doc_id;  // 记录当前文件已写入的最后一个 doc_id

			// 推进：每个刚出队的 parser 各取自己的下一个 doc 重新入队，读完即止。
			// 所有源文件从一开始就全部在队中，无需顺序激活下一个文件。
			for (auto parser_id : parser_ids) {
				if (parsers[parser_id].getNextDocMsg()) {
					q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), parser_id));
				}
			}
			
			// 当前 doc 已写入旧文件，新文件从归并队列的下一条 doc 开始。
			if (!q.empty() && compaction.sstable_size >= db->options->SSTABLE_SIZE_LIMIT) {
				flush_current_file(q.top().doc_id);
			}
		}
	// 收尾当前文件（若非空）。
	if (!sst_builder->doc_id_list.empty()) {
		doc_id_e = last_doc_id;
		gen_sstable_file();
	}
	else {
		delete sst_builder;
		delete temp_file_metadata;
		temp_file_metadata = nullptr;
	}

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
		uint32_t not_leaf_value;  // 改为uint32_t，直接存储非叶子节点的主键值
		bool is_null;
		size_t shard_node_index = 0;  // 仅对 shard 源有效：该节点在 ShardPreorder 前序数组中的下标

		/* 对于叶子节点 */
		// 先按照field_id排序，然后field_id相同情况下，就先看是否is_null了，如果is_null就排在后面，如果is_null相同，就看not_leaf_value，not_leaf_value小的排在前面
		// 其实如果is_null相同就无所谓了，因为这样not_leaf_value也一定是一样无意义的0，不会影响排序结果
		// 排序同类型的，一定是not_null的在前面

		/* 对于非叶子节点 */
		// 按照not_leaf_value排序，not_leaf_value一样的进行合并
		// 非叶子节点不会出现null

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
	void FileManager::merging_tree(Compaction& compaction, vector<DocumentSSTableParser>& parsers, vector<int>& file_ids, vector<size_t>& parser_ids, time_t time) {
		std::priority_queue<TreePointInformation> q;
		std::vector<uint16_t> counts; 
		counts.resize(parsers.size(), 0);
		uint16_t child_node_count = 0;
		// new_sstable_doc_tree_structure_size主要是为了之后改下面占位的这个地方的值的 
		size_t new_sstable_doc_tree_structure_size = compaction.new_sstable_doc_tree_structure.size();
		compaction.new_sstable_doc_tree_structure.push_back(0); // 先占个位置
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
			if (compaction.collection_schema->is_leaf[now_field_id]) {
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
				// 非叶子节点：主键值直接存在metadata的second字段中，不再从列存读取
				// 非叶子节点不会出现null
				uint32_t field_val = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].second;
				TreePointInformation info{
					parser_ids[i],
					now_field_id,
					field_val,
					false  // 非叶子节点不会出现null
				};
				q.push(info);
			}
		}
		while (!q.empty()) {
			// 协作式取消：DB 关闭时中止递归树归并（含所有递归帧），尽快解栈返回。
			// 上层外循环随后的 close 检查会丢弃本次半成品文件，故此处直接 return 安全。
			if (db->close.load(std::memory_order_relaxed)) return;
			vector<size_t> next_to_merge_parser_ids;
			auto info = q.top();
			q.pop();
			child_node_count ++;
			
			auto& now_parser = parsers[info.parser_id_in_parsers];

			// 说明当前已经遍历到叶子节点了
			if (compaction.collection_schema->is_leaf[info.field_id]) {
				std::vector<TreePointInformation> same_field_type_and_value_info;
				same_field_type_and_value_info.push_back(info);
				auto now_field_id = info.field_id;
				while (!q.empty() && now_field_id == q.top().field_id) {
					// 这些值，连带info.val，都应该放一起，按照file文件id找文件id最大的当正确最新值写入新的sstable中
					same_field_type_and_value_info.push_back(q.top());
					q.pop();
				}
			// 按照file_ids找文件id最大的当正确最新值写入新的sstable中
			// 优先 non-null：null 表示「该层未更新此字段」，真实值应由更旧层提供。
			// 仅在相同 nullness 时用 file_id 决定新旧。
			// 注意：file_id 必须用【有符号】类型比较——original_file_list 的 file_id 为 -1，
			// 若用无符号 idx_t 会变成 4294967295 恒大于 merge 源的 1，导致新旧方向反转、
			// 旧值覆盖新值。
			bool winner_is_null = same_field_type_and_value_info[0].is_null;
			int64_t max_file_id = file_ids[same_field_type_and_value_info[0].parser_id_in_parsers];
			size_t max_file_id_index = 0;
			for (size_t i = 1; i < same_field_type_and_value_info.size(); i++) {
				bool i_is_null = same_field_type_and_value_info[i].is_null;
				int64_t i_fid = file_ids[same_field_type_and_value_info[i].parser_id_in_parsers];
				if (!i_is_null && winner_is_null) {
					max_file_id = i_fid;
					max_file_id_index = i;
					winner_is_null = false;
				} else if (i_is_null == winner_is_null && i_fid > max_file_id) {
					max_file_id = i_fid;
					max_file_id_index = i;
				}
			}
				for (size_t i = 0; i < same_field_type_and_value_info.size(); i++) {
					auto now_info = same_field_type_and_value_info[i];
					if (i == max_file_id_index) {
						// 叶子节点在列存中的位置：非null取稠密下标并自增计数器；
						// null叶子在列存中没有存放位置，pos记为INF，且不占用（不自增）列存计数器。
						field_value_pos_in_columnar_data_t leaf_pos;
						if (!now_info.is_null) {
							// 先取值：getNextFieldValue 会顺序推进本 parser 的列存读游标（必须调用一次），
							// 同时返回 not_deleted（字段级删除标记：值自带 delete_ts<=compaction.time 时为 false）。
							auto [not_deleted, field_val] = getNextFieldValue(parsers[now_info.parser_id_in_parsers], now_info.field_id, compaction.collection_schema->fields[now_info.field_id].type, time);
							if (not_deleted) {
								compaction.columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
								compaction.columnar_data_is_deleted[now_info.field_id].push_back(false);
								compaction.field_value_list[now_info.field_id].push_back(std::make_pair(true, field_val));
								compaction.sstable_size += getFieldValueSize(field_val) + (true ? sizeof(time_t) : 0);
								compaction.null_mask_list[now_info.field_id].push_back(true);
								leaf_pos = compaction.columnar_data_counts[now_info.field_id];
								compaction.columnar_data_counts[now_info.field_id]++;
							}
							else {
								// 字段级墓碑：该值不落盘。必须在【归并阶段】就当作 null 处理
								// （null_mask=false、pos=INF、不占列存计数器），而非先按非 null 占位、
								// 再等 gen_sstable_file 翻转 null_mask。否则该叶子之后所有非 null 叶子的
								// leaf_pos 会比压实后的物理列存下标偏大（累积偏移），使 by-pos 读取
								// （getDocumentEntry / 点读，仅靠 pos==INF 判空、不查 null_mask）读到错位或越界值。
								compaction.null_mask_list[now_info.field_id].push_back(false);
								leaf_pos = std::numeric_limits<field_value_pos_in_columnar_data_t>::max();
							}
						}
						else {
							compaction.null_mask_list[now_info.field_id].push_back(false);
							leaf_pos = std::numeric_limits<field_value_pos_in_columnar_data_t>::max();
						}
						compaction.new_sstable_doc_tree_structure.push_back(0);
						compaction.new_sstable_doc_metadata.push_back(std::make_pair(now_info.field_id, leaf_pos));
						compaction.sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
						compaction.fa_point_list.push_back(new_sstable_doc_tree_structure_size); // 这个节点是新加入的节点，所以父节点就是new_sstable_doc_tree_structure_size
						find_lca(compaction, now_info.field_id, compaction.new_sstable_doc_metadata.size() - 1);
					}
					else {
						if (!now_info.is_null) {
							compaction.columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							compaction.columnar_data_is_deleted[now_info.field_id].push_back(true);
							// 关键：loser 源虽被 winner（file_id 更大者）覆盖、不写入新 sstable，
							// 但它在自己 parser 的列存里确实占一格，读游标是严格顺序的，
							// 必须调用 getNextFieldValue 推进一格并丢弃返回值。否则该 parser
							// 该字段的游标错位，下一个 doc 读取时越界（heap-buffer-overflow）。
							getNextFieldValue(parsers[now_info.parser_id_in_parsers], now_info.field_id,
								compaction.collection_schema->fields[now_info.field_id].type, time);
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
					if (compaction.collection_schema->is_leaf[now_field_id]) {
						// 如果是叶子节点，就可以暂时不读Field Value值，因为归并的时候就可以不用区分了，非叶子节点可能会存在field id一样，但是value值不一样的，代表不同的group；
						// 但是叶子节点，就不会存在这种情况，因为保证叶子节点是唯一的，也就是同一个非叶子结点下的叶子节点，field id都是不一样的，所以不需要通过value区分，只需要通过field id就可以区分。
						TreePointInformation next_info{
							info.parser_id_in_parsers,
							now_field_id,
							0,
							now_parser.getNextValueIsNull(now_field_id)
						};
						q.push(next_info);
					}
					else {
						// 非叶子节点：主键值直接从metadata的second字段获取
						uint32_t field_val = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].second;
						TreePointInformation next_info{
							info.parser_id_in_parsers,
							now_field_id,
							field_val,
							false  // 非叶子节点不会出现null
						};
						q.push(next_info);
					}	
				}
			}
		else { // 当前是非叶子节点,需要进行递归
			next_to_merge_parser_ids.push_back(info.parser_id_in_parsers);
			// 非叶子节点不再写入列存，主键值直接内联到metadata的second中
			compaction.new_sstable_doc_metadata.push_back(std::make_pair(info.field_id, (field_value_pos_in_columnar_data_t)info.not_leaf_value));
			compaction.sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
			compaction.fa_point_list.push_back(new_sstable_doc_tree_structure_size); // 这个节点是新加入的节点，所以父节点就是new_sstable_doc_tree_structure_size
			// 非叶子节点只写 to_root(k=1) mask（文档边界），不再落盘 null_mask（LCA 恒非 null）
			find_lca(compaction, info.field_id, compaction.new_sstable_doc_metadata.size() - 1);

			while (!q.empty() && info.field_id == q.top().field_id && info.not_leaf_value == q.top().not_leaf_value) {
				next_to_merge_parser_ids.push_back(q.top().parser_id_in_parsers);
				q.pop();
			}
			merging_tree(compaction, parsers, file_ids, next_to_merge_parser_ids, time);
			for (auto& parser_id : next_to_merge_parser_ids) {
				auto& now_parser = parsers[parser_id];
				counts[parser_id] --; // 计数器减一，如果减到0，则说明当前递归下的这个parser的所有孩子节点都已经处理完了
				if(counts[parser_id] == 0) {
					continue;
				}
				auto now_field_id = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;
				if (compaction.collection_schema->is_leaf[now_field_id]) {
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
					// 非叶子节点：主键值直接从metadata的second字段获取
					uint32_t field_val = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].second;
					TreePointInformation info{
						parser_id,
						now_field_id,
						field_val,
						false  // 非叶子节点不会出现null
					};
					q.push(info);
				}
			}
		}
		}
		compaction.new_sstable_doc_tree_structure[new_sstable_doc_tree_structure_size] = child_node_count; // 之前是占位的0，现在改成正确值
	}

	// 当前遍历到了node_idx节点，是field_id类型的字段，需要找这个节点与之前相同字段类型的节点的LCA
	// 叶子节点：计算各层 level mask（LCA 深度）。
	// 非叶子节点：只需要一层 to_root(k=1) mask，用于快速定位属于某个 doc 的 bitmap_lca 区段。
	//   语义：该字段在【当前文档】中【首次出现】记 0（文档边界），其余记 1。
	//   写出时 writeMaskList 以 k=1 生成 bit = (val < 1) = (val == 0)，即在每个文档
	//   该字段的首个节点处置 1、其余置 0，从而标记文档边界。
	//   注意：顶层 group（如 c_orders）的所有元素与「文档首元素」的 LCA 都是 root（深度 0），
	//   因此不能直接用 LCA 深度区分文档边界与同文档内的下一个 group 元素，必须用
	//   prev==0（当前文档内首次出现）来判定文档边界。
	void FileManager::find_lca(Compaction& compaction, field_type_t field_id, size_t node_idx) {
		// 边界检查
		if (field_id >= compaction.collection_schema->fields.size() ||
			node_idx >= compaction.fa_point_list.size()) {
			return;  // 越界，直接返回
		}

		// 非叶子节点：仅写 to_root(k=1) mask（文档边界）
		if (!compaction.collection_schema->is_leaf[field_id]) {
			if (compaction.prev_same_field_type_pos_in_json_pool[field_id] == 0) {
				// 当前文档内该字段首次出现 -> 文档边界（val=0 -> k=1 mask bit=1）
				compaction.lca_list[field_id].push_back(0);
			} else {
				// 同一文档内的后续出现 -> 非边界（val=1 -> k=1 mask bit=0）
				compaction.lca_list[field_id].push_back(1);
			}
			compaction.prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
			return;
		}

	if (compaction.prev_same_field_type_pos_in_json_pool[field_id] == 0) { // 如果之前没有这个字段类型，说明上个此字段类型在前面的其他json串中
		compaction.lca_list[field_id].push_back(0);
	} else {
		size_t l = compaction.prev_same_field_type_pos_in_json_pool[field_id];
		size_t r = node_idx;
		uint8_t tree_high = compaction.collection_schema->high[field_id];

		// 边界检查
		if (l >= compaction.fa_point_list.size() || r >= compaction.fa_point_list.size()) {
			compaction.lca_list[field_id].push_back(0);
			compaction.prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
			return;
		}

		l = compaction.fa_point_list[l];
		r = compaction.fa_point_list[r];
		tree_high--;
		uint8_t lca_depth;
		if (l == r) {
			lca_depth = tree_high;
		} else if (compaction.dp.find((static_cast<uint64_t>(l) << 32) | static_cast<uint64_t>(r)) == compaction.dp.end()) {
			auto x = (static_cast<uint64_t>(l) << 32) | static_cast<uint64_t>(r);
			// 攀爬到【节点本身】相等处即为 LCA，此时 tree_high 恰为 LCA 层级(high)。
			while(l != r){
				l =	compaction.fa_point_list[l];
				r = compaction.fa_point_list[r];
				tree_high--;
			}
			compaction.dp[x] = tree_high;
			lca_depth = tree_high;
		} else {
			lca_depth = compaction.dp[(static_cast<uint64_t>(l) << 32) | static_cast<uint64_t>(r)];
		}
		compaction.lca_list[field_id].push_back(lca_depth);
	}
		compaction.prev_same_field_type_pos_in_json_pool[field_id] = node_idx;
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
		std::lock_guard<std::mutex> lock(FileNumListMutex);
		if (FileNumList.size() <= collection_id)
			FileNumList.resize(collection_id + 1);
		if (FileNumList[collection_id].size() <= level)
			FileNumList[collection_id].resize(level + 1, 0);
		return FileNumList[collection_id][level]++;
	}

	// 将内存 shard 的 DocumentEntry 子树（根 node_idx）按前序 DFS 展开到 ShardPreorder，
	// 布局与 SSTable parser 的「前序三元组数组」完全一致：
	//   叶子：dfs=0；is_null = (end==0xFFFF)；raw = content.substr(begin,end-begin)（null 时为空）
	//   非叶子：dfs=孩子数；对齐pk(uint32)存于 point.begin，根节点为 0
	static void buildShardPreorder(const DocumentEntry* entry, size_t node_idx,
		const std::shared_ptr<CollectionSchema>& schema, ShardPreorder& sp)
	{
		if (!entry || node_idx >= entry->json_field_pool.size()) {
			return;
		}
		const auto& point = entry->json_field_pool[node_idx];
		field_type_t fid = point.field_type_index;
		// 叶子判定以「实际是否有孩子」为准，而非 schema->is_leaf[fid]：
		// 根节点 json_field_pool[0] 的 field_type_index 为 (uint16_t)-1=65535，
		// 用它索引 is_leaf 会越界；而根节点本身是有孩子的容器节点，必须按非叶子展开。
		bool has_children = (node_idx < entry->json_tree.size()) && !entry->json_tree[node_idx].empty();
		if (!has_children) {
			bool is_null = (point.end == NULL_LEAF_END);
			sp.dfs.push_back(0);
			sp.fid.push_back(fid);
			sp.second.push_back(0);
			sp.is_null.push_back(is_null ? 1 : 0);
			sp.raw.push_back(is_null ? std::string()
				: entry->read_leaf_value(point));
		} else {
			const auto& children = entry->json_tree[node_idx];
			sp.dfs.push_back(static_cast<uint16_t>(children.size()));
			sp.fid.push_back(fid);
			// 非叶子(lca)的对齐 pk 存于 point.begin，现为 uint32（数组下标，可超过 255），
			// 必须写入完整 32 位，切勿截断为 uint8，否则大数组元素 pk 会被破坏。
			uint32_t pk = (node_idx == 0) ? 0u : static_cast<uint32_t>(point.begin);
			sp.second.push_back(pk);
			sp.is_null.push_back(0);
			sp.raw.push_back(std::string());
			for (auto child : children) {
				buildShardPreorder(entry, child, schema, sp);
			}
		}
	}

	// ==================== MergeMemtableWithLevel0 实现 ====================
	// 将Shard（memtable）与Level 0的SSTable合并
	// 完全复用MergeSSTable的逻辑，只是用ShardParser适配器替换SSTable parser
VersionEdit* FileManager::MergeMemtableWithLevel0(Compaction& compaction)
{

		VersionEdit* edit = new VersionEdit();
		// 从collection获取schema
		auto collection = db->collection_manager->get_collection(compaction.label_id);
		if (!collection || !collection->schema) {
			throw std::runtime_error("Collection or schema not found for collection_id: " + std::to_string(compaction.label_id));
		}
		const bool debug_compaction_identity = std::getenv("BLEND_DEBUG_COMPACTION_IDENTITY") != nullptr;
		auto check_compaction_identity = [&](const Compaction& c, doc_id_t output_doc_id, const char* stage) {
			if (!debug_compaction_identity) return;
			static std::atomic<uint64_t> debug_samples{0};
			int64_t actual_cid = 0;
			bool found = false;
			for (size_t ni = 1; ni < c.new_sstable_doc_metadata.size() && ni < c.new_sstable_doc_tree_structure.size(); ++ni) {
				if (c.new_sstable_doc_metadata[ni].first != 0 || c.new_sstable_doc_tree_structure[ni] != 0) continue;
				auto pos = c.new_sstable_doc_metadata[ni].second;
				if (pos == std::numeric_limits<field_value_pos_in_columnar_data_t>::max() || pos >= c.field_value_list[0].size()) break;
				const auto& value = c.field_value_list[0][pos].second;
				if (auto p = std::get_if<int64_t>(&value)) { actual_cid = *p; found = true; }
				break;
			}
			doc_id_t indexed_doc = found ? collection->find_doc_id_by_primary_key(std::to_string(actual_cid)) : 0;
			if (debug_samples.fetch_add(1, std::memory_order_relaxed) < 10 || !found || indexed_doc != output_doc_id)
				std::cerr << "[compaction-identity] stage=" << stage << " doc=" << output_doc_id
					<< " c_id=" << (found ? std::to_string(actual_cid) : "null")
					<< " index_doc=" << indexed_doc << "\n";
		};
		{
			std::unique_lock<wp_shared_mutex> version_lock(db->version_mutex);
			auto* current = db->current_version;
			if (current && current->FileIndex.size() > compaction.label_id && current->FileIndex[compaction.label_id].size() > 0) {
				auto& level0 = current->FileIndex[compaction.label_id][0];
				for (auto* file : level0) {
					if (!file || file->merging) continue;
					if (file->doc_id_b <= compaction.Persistence->doc_id_e && file->doc_id_e >= compaction.Persistence->doc_id_b) {
						file->merging = true;
						compaction.original_file_list.push_back(file);
					}
				}
			}
		}
		doc_id_t doc_id_b = MAXDOCID;
		doc_id_t doc_id_e;
		for (auto file : compaction.original_file_list) {
			if (file->doc_id_b < doc_id_b) {
				doc_id_b = file->doc_id_b;
			}
		}
		doc_id_b = min(doc_id_b, compaction.Persistence->doc_id_b);
	// 不再强制 doc_id 桶对齐：SSTable 仅按 128MB 大小切分，每个 SSTable 的
	// doc_id 范围由实际归并的文档决定。VersionIterator 改为基于范围覆盖定位。
	doc_id_t last_doc_id = doc_id_b;                     // 当前文件已写入的最后一个 doc_id
		compaction.collection_schema = collection->schema;
		std::shared_ptr<FileWriter> file_writer;
		DocumentSSTableBuilder* sst_builder = nullptr;
		FileMetaData* temp_file_metadata = nullptr;
		doc_offset_t now_doc_offset = 0;
		// 初始化lambda（完全复用MergeSSTable的逻辑）
		auto init_when_create_new_sstable = [&]() {
			// Clear and shrink to release memory back to the system
			for (auto& vec : compaction.columnar_data_correspond_parser_id_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.columnar_data_is_deleted) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.field_value_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.lca_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			for (auto& vec : compaction.null_mask_list) {
				vec.clear();
				vec.shrink_to_fit();
			}
			compaction.columnar_data_correspond_parser_id_list.clear();
			compaction.columnar_data_is_deleted.clear();
			compaction.columnar_data_counts.clear();
			compaction.field_value_list.clear();
			compaction.columnar_data_correspond_parser_id_list.resize(compaction.collection_schema->fields.size());
			compaction.columnar_data_is_deleted.resize(compaction.collection_schema->fields.size());
			compaction.columnar_data_counts.resize(compaction.collection_schema->fields.size(), 0);
			compaction.field_value_list.resize(compaction.collection_schema->fields.size());
			compaction.lca_list.clear();
			compaction.lca_list.resize(compaction.collection_schema->fields.size());
			compaction.null_mask_list.clear();
			compaction.null_mask_list.resize(compaction.collection_schema->fields.size());
			compaction.sstable_size = 0;
			auto label_id = compaction.label_id;
			auto file_id = GetFileID(label_id, compaction.target_level);
			temp_file_metadata = new FileMetaData(label_id,
				compaction.target_level, doc_id_b,
				file_id, collection->name);
			std::string file_name = temp_file_metadata->file_name;
			file_writer = std::make_shared<FileWriter>(db->options->STORAGE_DIR + "/" + file_name);
			sst_builder = new DocumentSSTableBuilder(file_writer, db->options);
			sst_builder->SetSchema(compaction.collection_schema);

			// 记录当前的doc_offset，doc_offset就是归并了一些doc之后，这些doc的tree_structure的offset（tree_structure是个三元组的列表，doc_offset就是这些三元组的个数之和）
			now_doc_offset = 0;
		};

		auto gen_sstable_file = [&]() {
			// 注意：SetSchema() 会把这 4 个元数据数组 resize 成 N 个 0，
			// 而本函数全程用 push_back 重建它们；若不先清空，写出的 part4
			// 会读到 SetSchema 预填的 0（count/len 全为 0），导致读取侧错乱。
			sst_builder->field_type_count.clear();
			sst_builder->field_data_len.clear();
			sst_builder->field_type_include_null_count.clear();
			sst_builder->field_type_offset_list.clear();

			sst_builder->columnar_data_offset = sst_builder->getCurrentFileOffset();

			// 写入列存数据
			for (field_type_t field_id = 0; field_id < compaction.columnar_data_correspond_parser_id_list.size(); field_id++) {
				// 非叶子字段无列存数据。LCA 节点不会出现 null，故不再落盘 null_mask，
				// 只写 to_root(k=1) mask（文档边界），供 get_kth_mask_for_field_id 定位 bitmap_lca 区段。
				if (!compaction.collection_schema->is_leaf[field_id]) {
					// include_null_count 仍表示该字段的节点数(= mask 位数)，须在 writeMaskList 之前取，
					// 因为 writeMaskList 会向 lca_list push_back 一个哨兵 0。
					size_t lca_node_count = compaction.lca_list[field_id].size();
					sst_builder->writeMaskList(field_id, compaction.lca_list[field_id]);
					sst_builder->field_type_count.push_back(0);
					sst_builder->field_data_len.push_back(0);
					sst_builder->field_type_include_null_count.push_back(lca_node_count);
					sst_builder->field_type_offset_list.push_back(sst_builder->getCurrentFileOffset() - sst_builder->columnar_data_offset);
					continue;
				}

				// field_count 记录该叶子字段的非 null 值个数（= field_type_count）。必须用 uint32：
				// 高基数叶子字段（如 L3 的 ol_quantity）在单个 SSTable 内的值个数会超过 65535，
				// uint16 回绕会使 field_type_count 偏小，导致 seed/非 null 位图/变长 offset 读取与
				// mask 错位，跨层查询（x 位于深层，如 Q2/Q4/Q5）结果整体错乱。
				uint32_t field_count = 0;
				uint64_t field_data_len = 0;

				size_t cnt = 0;
				// 判断是否是变长字段
				bool is_variable_length_data = (compaction.collection_schema->fields[field_id].type == FieldType::STRING)
				|| (compaction.collection_schema->fields[field_id].type == FieldType::ARRAY)
				|| (compaction.collection_schema->fields[field_id].type == FieldType::BINARY);

				// 记录变长数据的offset，这个长度跟落盘次数是一致的，需要考虑删除标记的长度，因为删除标记（如果有）和data部分是一起落盘的
				std::vector<sstable_offset_t> variable_length_data_offsets;
				sstable_offset_t now_variable_length_data_offset = 0;
				auto field_value_list_iter = compaction.field_value_list[field_id].begin();
				for (size_t j = 0; j < compaction.columnar_data_correspond_parser_id_list[field_id].size(); j++) {
					if (compaction.columnar_data_is_deleted[field_id][j]) {
						continue;
					}
					auto parser_id = compaction.columnar_data_correspond_parser_id_list[field_id][j];
					auto [not_deleted, field_val] = *field_value_list_iter;
					field_value_list_iter++;

					if (true) { // 如果是更新字段，落盘的时候需要考虑删除标记
						// 找到第一个为true的null掩码，此时这个掩码和当前getNextFieldValue获取的field_val的值是相匹配的，如果这个值因为删除标记需要删除的话，就直接变为null，所以需要改这个compaction.null_mask_list
						while (!compaction.null_mask_list[field_id][cnt]) {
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
							compaction.null_mask_list[field_id][cnt] = false;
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
				sst_builder->writeNullMaskList(field_id, compaction.null_mask_list[field_id]);

				// 落盘mask
				sst_builder->writeMaskList(field_id, compaction.lca_list[field_id]);

				sst_builder->field_type_count.push_back(field_count);
				sst_builder->field_data_len.push_back(field_data_len);
				sst_builder->field_type_include_null_count.push_back(compaction.null_mask_list[field_id].size());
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
			if (std::getenv("BLEND_DEBUG_COMPACTION_ROUNDTRIP")) {
				DocumentSSTableParser verify_parser(db->ReaderCaches->find(temp_file_metadata), db->options, collection->schema);
				size_t checked = 0;
				while (checked < verify_parser.getDocCount() && verify_parser.getNextDocMsg()) {
					doc_id_t verify_doc = verify_parser.getNowDocId();
					if (!verify_parser.getNextDocTreeStructure()) { ++checked; continue; }
					const auto& verify_md = verify_parser.getNowDocMetadata();
					const auto& verify_dfs = verify_parser.getNowDocTreeStructure();
					bool found = false;
					int64_t verify_cid = 0;
					for (size_t ni = 1; ni < verify_md.size() && ni < verify_dfs.size(); ++ni) {
						if (verify_md[ni].first != 0 || verify_dfs[ni] != 0) continue;
						auto pos = verify_md[ni].second;
						if (pos != std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) {
							auto value = verify_parser.getSpecialPositionFieldValue<int64_t>(0, pos, MAXTIME);
							if (value.first) { verify_cid = value.second; found = true; }
						}
						break;
					}
					doc_id_t indexed = found ? collection->find_doc_id_by_primary_key(std::to_string(verify_cid)) : 0;
					if (!found || indexed != verify_doc)
						std::cerr << "[compaction-roundtrip] stage=MergeMemtableWithLevel0 file=" << temp_file_metadata->file_name
							<< " doc=" << verify_doc << " c_id=" << (found ? std::to_string(verify_cid) : "null")
							<< " index_doc=" << indexed << '\n';
					++checked;
				}
			}

			// 整理整个新的sstable的文件信息
			// 暂时用不到布隆过滤器，先不管
			temp_file_metadata->filter = nullptr;
			// temp_file_metadata->filter = sst_builder->GetSSTableDocBitmap(); //获取布隆过滤器filter
			delete sst_builder;
			temp_file_metadata->file_size = file_writer->file_size();
			temp_file_metadata->doc_id_e = doc_id_e;

			edit->EditFileList.push_back(std::move(*temp_file_metadata));
			delete temp_file_metadata;
			temp_file_metadata = nullptr;
		};

		// flush_current_file：结束当前文件并以 new_doc_id_b 开启新文件。
		// 若当前文件为空（无 doc），则直接丢弃，避免生成空文件 / 未注册的孤儿文件。
		auto flush_current_file = [&](doc_id_t new_doc_id_b) {
			if (!sst_builder->doc_id_list.empty()) {
				doc_id_e = last_doc_id;
				gen_sstable_file();
			}
			else {
				delete sst_builder;
				delete temp_file_metadata;
				temp_file_metadata = nullptr;
			}
			doc_id_b = new_doc_id_b;
			init_when_create_new_sstable();
		};

		init_when_create_new_sstable();

		// 构建parser列表和file_ids
		// parsers只包含SSTable的parser，不包含shard的parser
		std::vector<DocumentSSTableParser> parsers;
		std::vector<int> file_ids;

		// 添加original_file_list的parser（相当于Level 0的文件）
		for (auto& file : compaction.original_file_list)
		{
			auto reader = db->ReaderCaches->find(file);
			parsers.emplace_back(reader, db->options, compaction.collection_schema);
			file_ids.push_back(-1);  // original_file_list的file_id = -1
		}

		// Shard parser索引（不在parsers中，单独处理）
		const size_t shard_parser_idx = parsers.size();  // 使用parsers.size()作为shard的索引

		// 创建ShardParser来访问shard的文档
		ShardParser shard_parser(compaction.Persistence, compaction.collection_schema);

		// Debug: 输出shard中的文档数量 (disabled for production)
		// std::cout << "[DEBUG] Shard doc_pool size: " << compaction.Persistence->doc_pool.size()
		//           << ", doc_id2pool_index size: " << compaction.Persistence->doc_id2pool_index->size() << std::endl;

		std::priority_queue<SingelDocInformation> q;

		// 真正的 k 路归并：初始把所有 original_file_list（L0）文件的第一个 doc
		// 全部入队。L0 文件 doc_id 区间高度重叠，必须让所有文件同时参与归并，
		// 才能保证 doc_id 全局单调、相同 doc_id 汇聚去重、桶对齐永不回退。
		for (size_t i = 0; i < parsers.size(); ++i) {
			if (parsers[i].getNextDocMsg()) {
				q.push(SingelDocInformation(parsers[i].getNowDocId(), i));
			}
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
			// 协作式取消：DB 关闭时尽快中止在途归并，清理半成品文件后返回 NULL，
			// 让析构的 join 快速返回，避免被一次巨型 memtable+L0 归并长时间阻塞。
			if (db->close.load(std::memory_order_relaxed)) {
				std::cerr << "[MergeMemtableWithLevel0] cooperative abort hit" << std::endl;
				if (sst_builder != nullptr) { delete sst_builder; sst_builder = nullptr; }
				if (temp_file_metadata != nullptr) {
					unlink((db->options->STORAGE_DIR + "/" + temp_file_metadata->file_name).c_str());
					delete temp_file_metadata; temp_file_metadata = nullptr;
				}
				delete edit;
				return nullptr;
			}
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
			compaction.new_sstable_doc_tree_structure.clear();
			compaction.new_sstable_doc_metadata.clear();
			compaction.fa_point_list.clear();
			compaction.prev_same_field_type_pos_in_json_pool.clear();
			compaction.prev_same_field_type_pos_in_json_pool.resize(compaction.collection_schema->fields.size(), 0);
			compaction.dp.clear();

			compaction.new_sstable_doc_metadata.push_back(std::make_pair(0, 0)); // 头节点是个虚拟节点，理论上不需要存，但是为了方便不易错以及把 compaction.new_sstable_doc_tree_structure 和 compaction.new_sstable_doc_metadata 一对一对齐，所以加了个空的当填充物
			compaction.fa_point_list.push_back(0); // 同样这个头节点已经没有父节点了，所以直接填0

			// 判断是否包含shard的doc
			bool has_shard_doc = false;
			for (auto pid : parser_ids) {
				if (pid == shard_parser_idx) {
					has_shard_doc = true;
					break;
				}
			}

			// ==== doc 级墓碑合并（复用 file_id 层级新旧序）====
			// shard 是最新来源（file_id 概念上 = 1），original_file_list 的 SSTable
			// 为较旧来源（file_id = -1）。若最新来源是墓碑 -> 输出 doc 级墓碑（空树），
			// 跳过树归并（这同时修复了删除文档在 flush 时被下层数据“复活”的 bug）；
			// 否则剔除所有墓碑来源后再归并（墓碑树为空，传入归并逻辑会越界）。
			bool doc_is_tombstone = false;
			time_t doc_tomb_ts = 0;

		if (has_shard_doc) {
			// shard + original_file_list（可能为空）。
			// 收集该 doc 在 shard 内的版本链（新->旧，墓碑截断）。
			std::vector<std::shared_ptr<DocumentEntry>> chain;  // 新→旧
			bool shard_tombstone = false;
			time_t shard_tomb_ts = 0;
			{
				auto shard = compaction.Persistence;
				std::shared_lock<wp_shared_mutex> lk(shard->mutex);
				using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
				SkipListType::Accessor acc(shard->doc_id2pool_index);
				auto it = acc.find(std::make_pair(doc.doc_id, static_cast<idx_t>(0)));
				if (it != acc.end()) {
					idx_t cur = it->second;
					while (cur != NONEINDEX && cur < shard->doc_pool.size()) {
						auto& e = shard->doc_pool[cur];
						if (e.deleted) {
							// 墓碑截断：若它是最新版本则 doc 已删除；
							// 否则更旧版本属于删除前历史，不参与归并（防删除后复活）。
							if (chain.empty()) {
								shard_tombstone = true;
								shard_tomb_ts = e.timestamp;
							}
							break;
						}
						chain.push_back(std::make_shared<DocumentEntry>(e));
						cur = e.prev_version;
					}
				}
			}

			if (shard_tombstone) {
				// shard 侧最新为删除标记：shard 最新 -> doc 级墓碑，覆盖所有较旧数据
				doc_is_tombstone = true;
				doc_tomb_ts = shard_tomb_ts;
			}
			else {
				// UpdateDocument materializes a complete merged tree before placing it
				// in the shard. The newest shard entry is therefore the only shard source
				// for this doc during flush. Re-merging older complete versions duplicates
				// repeated GROUPARRAY nodes and can associate sibling columns with the
				// wrong logical element.
				std::vector<ShardPreorder> sp_storage;
				const size_t versions_to_materialize = std::min<size_t>(chain.size(), 1);
				for (size_t vi = 0; vi < versions_to_materialize; ++vi) {
					auto& e = chain[vi];
					if (e->json_field_pool.empty()) continue;
					ShardPreorder sp;
					buildShardPreorder(e.get(), 0, compaction.collection_schema, sp);
					if (!sp.dfs.empty()) sp_storage.push_back(std::move(sp));
				}
				// UpdateDocument materializes a complete self-contained tree before
				// placing it in the shard.  The newest shard version therefore
				// already contains every value from older SSTables; merging it with
				// those SSTables again is redundant and unsafe when an older file was
				// produced by a partial-update implementation.  For a live shard
				// document, use only the newest complete shard source.  Older
				// SSTables remain inputs for documents that have no shard version.
				std::vector<size_t> active_ids;
				active_ids.reserve(sp_storage.size());
				if (sp_storage.empty()) {
					// 防护：shard 侧无有效数据（如取不到 entry）。这种情况
					// 不应发生；不要用旧 SSTable 复活一个已经更新的文档。
				}
				else {
					// 注意：必须在 sp_storage 完全构建后再取指针（vector 扩容会搬移元素）
					std::vector<ShardPreorder*> shard_sps;
					shard_sps.reserve(sp_storage.size());
					for (size_t i = 0; i < sp_storage.size(); ++i) {
						shard_sps.push_back(&sp_storage[i]);
						active_ids.push_back(shard_parser_idx + i);
					}
					merging_tree_with_shard(compaction, parsers, file_ids, active_ids, shard_sps,
						shard_parser_idx, doc.doc_id, compaction.time);
				}
			}

			// The shard entry is a complete materialized version, so older SSTable
			// trees are intentionally excluded from the tree merge above.  Their
			// parsers have still been positioned at this document and their null-mask
			// and value cursors must be consumed before the next document is read.
			// Otherwise the next old-SSTable value can be attached to the wrong doc.
			for (auto pid : parser_ids) {
				if (pid == shard_parser_idx || pid >= parsers.size()) continue;
				auto& old_parser = parsers[pid];
				const auto& metadata = old_parser.getNowDocMetadata();
				const auto& tree = old_parser.getNowDocTreeStructure();
				for (size_t ni = 0; ni < metadata.size() && ni < tree.size(); ++ni) {
					const field_type_t fid = metadata[ni].first;
					if (fid >= compaction.collection_schema->fields.size()) continue;
					if (!compaction.collection_schema->is_leaf[fid] || tree[ni] != 0) continue;
					if (old_parser.getNextValueIsNull(fid)) continue;
					getNextFieldValue(old_parser, fid,
						compaction.collection_schema->fields[fid].type, compaction.time);
				}
			}
		}
			else {
				// 只有 original_file_list：按 (file_id, delete_ts) 选最新来源
				int best_fid = std::numeric_limits<int>::min();
				time_t best_ts = 0;
				for (auto pid : parser_ids) {
					int fid = file_ids[pid];
					time_t dts = parsers[pid].getNowDocDeleteTs();
					if (fid > best_fid || (fid == best_fid && dts > best_ts)) {
						best_fid = fid;
						best_ts = dts;
					}
				}
				if (best_ts > 0) {
					doc_is_tombstone = true;
					doc_tomb_ts = best_ts;
				}
				else {
					// 剔除墓碑来源后归并
					std::vector<size_t> active_ids;
					active_ids.reserve(parser_ids.size());
					for (auto pid : parser_ids) {
						if (parsers[pid].getNowDocDeleteTs() == 0) active_ids.push_back(pid);
					}
					merging_tree(compaction, parsers, file_ids, active_ids, compaction.time);
				}
			}

			// 归并可能因关闭而提前解栈返回，树结构/元数据为半成品，不能写入；
			// 直接回到外循环顶部由 close 检查丢弃半成品文件。
			if (db->close.load(std::memory_order_relaxed)) continue;

			sst_builder->writeSingelJsonTreeStructure(compaction.new_sstable_doc_tree_structure, compaction.new_sstable_doc_metadata);
			check_compaction_identity(compaction, doc.doc_id, "MergeMemtableWithLevel0");

			// Debug: 输出每个文档的树节点数量 (disabled for production)
			// std::cout << "[DEBUG] Doc " << doc.doc_id << " has "
			//           << compaction.new_sstable_doc_tree_structure.size() << " tree nodes, "
			//           << compaction.new_sstable_doc_metadata.size() << " metadata entries" << std::endl;

			// 更新当前的doc_offset，以三元组(dfs,field_type,field_value_pos_in_columnar_data)来代表一个树节点，doc_offset就是已经归并的树结构的三元组的个数之和
			now_doc_offset += compaction.new_sstable_doc_tree_structure.size();

			// 向 sst_builder 中的doc_id_list和doc_offset_list中添加数据
			sst_builder->doc_id_list.push_back(doc.doc_id);
			sst_builder->doc_offset_list.push_back(now_doc_offset);
			sst_builder->doc_delete_ts_list.push_back(doc_tomb_ts); // doc 级墓碑时间戳（0 表示存活）
			last_doc_id = doc.doc_id;  // 记录当前文件已写入的最后一个 doc_id

			// 推进数据源
			for (auto parser_id : parser_ids) {
				if (parser_id == shard_parser_idx) {
					// shard的迭代器 - 获取下一个doc
					if (shard_parser.next()) {
						q.push(SingelDocInformation(shard_parser.getNowDocId(), parser_id));
					}
				}
				else {
					// original_file_list的parser：取自己的下一个 doc 重新入队，读完即止。
					// 所有 L0 文件从一开始就全部在队中，无需顺序激活下一个文件。
					if (parsers[parser_id].getNextDocMsg()) {
						q.push(SingelDocInformation(parsers[parser_id].getNowDocId(), parser_id));
					}
				}
			}

			// 当前 doc 已写入旧文件，新文件从归并队列的下一条 doc 开始。
			if (!q.empty() && compaction.sstable_size >= db->options->SSTABLE_SIZE_LIMIT) {
				flush_current_file(q.top().doc_id);
			}
		}
		// 收尾当前文件（若非空）。
		if (!sst_builder->doc_id_list.empty()) {
			doc_id_e = last_doc_id;
			gen_sstable_file();
		}
		else {
			delete sst_builder;
			delete temp_file_metadata;
			temp_file_metadata = nullptr;
		}

		// 标记original_file_list中的文件为删除
		for (auto& file : compaction.original_file_list)
		{
			edit->EditFileList.push_back(std::move(*file));
			edit->EditFileList.back().deletion = true;
		}

		return edit;
	}

// ==================== merging_tree_with_shard 实现 ====================
// 将内存 shard 的 DocumentEntry 预展开为前序数组（ShardPreorder），再用与
// merging_tree 完全一致的索引推进逻辑做归并：SSTable 源逐字照搬 merging_tree
// 以保持已验证行为，shard 版本链（新→旧）的每个版本作为一个独立源，
// 用各自的游标推进并按 schema 类型转换值；file_id 按版本新旧区分
//（最新版本 = N，最旧 = 1，SSTable = -1），配合「非 null 优先、同 nullness
// 取 file_id 大者」的 winner 规则，保证同 shard 多版本的中间值不丢失。
void FileManager::merging_tree_with_shard(
	Compaction& compaction,
	vector<DocumentSSTableParser>& parsers,
	vector<int>& file_ids,
	vector<size_t>& parser_ids,
	std::vector<ShardPreorder*>& shard_sps,
	size_t shard_base_idx,
	doc_id_t doc_id,
	time_t time)
{
	// 本次归并的源里若没有 shard 版本，直接委托已验证的 merging_tree
	bool has_shard = false;
	for (auto pid : parser_ids) {
		if (pid >= shard_base_idx) { has_shard = true; break; }
	}
	if (!has_shard) {
		merging_tree(compaction, parsers, file_ids, parser_ids, time);
		return;
	}

	auto& schema = compaction.collection_schema;

	// 把 shard 的原始字符串按 schema 字段类型转换为 typed FieldValue
	auto shard_value_to_typed = [&](const std::string& raw, FieldType type) -> FieldValue {
		switch (type) {
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY:
				return FieldValue(raw);
			case FieldType::INT32:
				return FieldValue(static_cast<int32_t>(raw.empty() ? 0 : std::stol(raw)));
			case FieldType::INT64:
			case FieldType::TIMESTAMP:
				return FieldValue(static_cast<int64_t>(raw.empty() ? 0 : std::stoll(raw)));
			case FieldType::DOUBLE:
				return FieldValue(raw.empty() ? 0.0 : std::stod(raw));
			case FieldType::BOOL:
				return FieldValue(raw == "true" || raw == "1");
			case FieldType::UINT8:
				return FieldValue(static_cast<uint8_t>(raw.empty() ? 0 : std::stoul(raw)));
			default:
				return FieldValue(std::string());
		}
	};

	// 每个 shard 版本源的游标存在各自的 ShardPreorder.index 中（跨递归帧共享，
	// 与单版本时代 sp.index 的语义一致；切勿用递归帧局部变量，否则每层递归都会重置游标）。
	std::priority_queue<TreePointInformation> q;
	std::vector<uint16_t> counts;
	counts.resize(parsers.size() + shard_sps.size(), 0);  // SSTable 源 + 各 shard 版本源
	uint16_t child_node_count = 0;
	size_t new_sstable_doc_tree_structure_size = compaction.new_sstable_doc_tree_structure.size();
	compaction.new_sstable_doc_tree_structure.push_back(0);  // 先占个位置

	// 进入某个源的当前节点：读取孩子数到 counts，游标前进到第一个孩子
	auto enter_source = [&](size_t parser_id) {
		if (parser_id >= shard_base_idx) {
			size_t v = parser_id - shard_base_idx;
			size_t old_index = shard_sps[v]->index++;
			counts[parser_id] = shard_sps[v]->dfs[old_index];
		} else {
			auto& now_parser = parsers[parser_id];
			size_t old_index = now_parser.incrementAndGetNowDocTreeStructureIndex();
			counts[parser_id] = now_parser.getNowDocTreeStructure()[old_index];
		}
	};

	// 把某个源「当前游标所指节点」封装为 TreePointInformation 入队
	auto push_node = [&](size_t parser_id) {
		if (parser_id >= shard_base_idx) {
			size_t v = parser_id - shard_base_idx;
			auto& sp = *shard_sps[v];
			size_t cur = sp.index;
			field_type_t fid = sp.fid[cur];
			TreePointInformation info{};
			info.parser_id_in_parsers = parser_id;
			info.field_id = fid;
			info.shard_node_index = cur;
			if (schema->is_leaf[fid]) {
				info.not_leaf_value = 0;
				info.is_null = (sp.is_null[cur] != 0);
			} else {
				info.not_leaf_value = sp.second[cur];
				info.is_null = false;
			}
			q.push(info);
		} else {
			auto& now_parser = parsers[parser_id];
			field_type_t fid = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].first;
			if (schema->is_leaf[fid]) {
				TreePointInformation info{ parser_id, fid, 0, now_parser.getNextValueIsNull(fid) };
				q.push(info);
			} else {
				uint32_t field_val = now_parser.getNowDocMetadata()[now_parser.getNowDocTreeStructureIndex()].second;
				TreePointInformation info{ parser_id, fid, field_val, false };
				q.push(info);
			}
		}
	};

	// 初始化：进入每个源并入队其第一个孩子
	for (size_t i = 0; i < parser_ids.size(); i++) {
		size_t parser_id = parser_ids[i];
		if (parser_id < shard_base_idx && parser_id >= parsers.size()) {
			continue;  // 无效 SSTable parser 索引
		}
		enter_source(parser_id);
		if (counts[parser_id] > 0) {
			push_node(parser_id);
		}
	}

	while (!q.empty()) {
		// 协作式取消：DB 关闭时中止 shard 路径的递归树归并，尽快解栈返回。
		if (db->close.load(std::memory_order_relaxed)) return;
		vector<size_t> next_to_merge_parser_ids;
		auto info = q.top();
		q.pop();
		child_node_count++;

		if (schema->is_leaf[info.field_id]) {
			// ---------- 叶子节点归并 ----------
			std::vector<TreePointInformation> same_field_type_and_value_info;
			same_field_type_and_value_info.push_back(info);
			auto now_field_id = info.field_id;
			while (!q.empty() && now_field_id == q.top().field_id) {
				same_field_type_and_value_info.push_back(q.top());
				q.pop();
			}

			// 选 winner：优先 non-null（null 表示「该层未更新此字段」，真实值由更旧层提供）；
			// 相同 nullness 时取 file_id 最大者（shard 最新版本 = N > 最旧 = 1 > SSTable = -1）。
			// 注意：file_id 必须用【有符号】类型比较（SSTable 源为 -1，无符号化会反转为最大）。
			auto file_id_of = [&](const TreePointInformation& t) -> int64_t {
				if (t.parser_id_in_parsers >= shard_base_idx) {
					size_t v = t.parser_id_in_parsers - shard_base_idx;
					return (int64_t)(shard_sps.size() - v);  // 版本越新 file_id 越大
				}
				return (int64_t)file_ids[t.parser_id_in_parsers];
			};
			bool winner_is_null = same_field_type_and_value_info[0].is_null;
			int64_t max_file_id = file_id_of(same_field_type_and_value_info[0]);
			size_t max_file_id_index = 0;
			for (size_t k = 1; k < same_field_type_and_value_info.size(); k++) {
				bool k_is_null = same_field_type_and_value_info[k].is_null;
				int64_t k_fid = file_id_of(same_field_type_and_value_info[k]);
				if (!k_is_null && winner_is_null) {
					max_file_id = k_fid;
					max_file_id_index = k;
					winner_is_null = false;
				} else if (k_is_null == winner_is_null && k_fid > max_file_id) {
					max_file_id = k_fid;
					max_file_id_index = k;
				}
			}

			for (size_t k = 0; k < same_field_type_and_value_info.size(); k++) {
				auto now_info = same_field_type_and_value_info[k];
				bool now_is_shard = (now_info.parser_id_in_parsers >= shard_base_idx);
				if (now_info.field_id >= schema->fields.size()) {
					continue;  // 跳过无效 field_id
				}
				if (k == max_file_id_index) {
					// 叶子节点在列存中的位置：非null取稠密下标并自增计数器；
					// null叶子在列存中没有存放位置，pos记为INF，且不占用（不自增）列存计数器。
					field_value_pos_in_columnar_data_t leaf_pos;
					if (!now_info.is_null) {
						// 先取值：SSTable 源需顺序推进列存读游标；shard 源恒 not_deleted=true。
						std::pair<bool, FieldValue> field_val_pair;
						if (now_is_shard) {
							size_t v = now_info.parser_id_in_parsers - shard_base_idx;
							const std::string& raw = shard_sps[v]->raw[now_info.shard_node_index];
							field_val_pair = std::make_pair(true,
								shard_value_to_typed(raw, schema->fields[now_info.field_id].type));
						} else {
							field_val_pair = getNextFieldValue(parsers[now_info.parser_id_in_parsers],
								now_info.field_id, schema->fields[now_info.field_id].type, time);
						}
						if (field_val_pair.first) {
							compaction.columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							compaction.columnar_data_is_deleted[now_info.field_id].push_back(false);
							compaction.field_value_list[now_info.field_id].push_back(field_val_pair);
							compaction.sstable_size += getFieldValueSize(field_val_pair.second) + sizeof(time_t);
							compaction.null_mask_list[now_info.field_id].push_back(true);
							leaf_pos = compaction.columnar_data_counts[now_info.field_id];
							compaction.columnar_data_counts[now_info.field_id]++;
						} else {
							// 字段级墓碑：与 merging_tree 同理，归并阶段即当 null 处理，
							// 保证 leaf_pos 与压实后的物理列存下标严格一致（by-pos 读取才正确）。
							compaction.null_mask_list[now_info.field_id].push_back(false);
							leaf_pos = std::numeric_limits<field_value_pos_in_columnar_data_t>::max();
						}
					} else {
						compaction.null_mask_list[now_info.field_id].push_back(false);
						leaf_pos = std::numeric_limits<field_value_pos_in_columnar_data_t>::max();
					}
					compaction.new_sstable_doc_tree_structure.push_back(0);
					compaction.new_sstable_doc_metadata.push_back(std::make_pair(now_info.field_id, leaf_pos));
					compaction.sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
					compaction.fa_point_list.push_back(new_sstable_doc_tree_structure_size);
					find_lca(compaction, now_info.field_id, compaction.new_sstable_doc_metadata.size() - 1);
					} else {
						if (!now_info.is_null) {
							compaction.columnar_data_correspond_parser_id_list[now_info.field_id].push_back(now_info.parser_id_in_parsers);
							compaction.columnar_data_is_deleted[now_info.field_id].push_back(true);
							// 关键：SSTable loser 源必须推进列存读游标（顺序游标，漏推进会错位越界）；
							// shard 源在内存中按 index 直接取值、无顺序游标，故无需推进。
							if (!now_is_shard) {
								getNextFieldValue(parsers[now_info.parser_id_in_parsers], now_info.field_id,
									schema->fields[now_info.field_id].type, time);
						}
					}
				}
			}

			// 推进每个源到下一个兄弟（叶子消耗一格）
			for (auto& leaf_info : same_field_type_and_value_info) {
				size_t parser_id = leaf_info.parser_id_in_parsers;
				if (parser_id >= shard_base_idx) {
					shard_sps[parser_id - shard_base_idx]->index++;  // 叶子前进一格到兄弟
				} else {
					parsers[parser_id].incrementAndGetNowDocTreeStructureIndex();
				}
				counts[parser_id]--;
				if (counts[parser_id] == 0) {
					continue;
				}
				push_node(parser_id);
			}
		} else {
			// ---------- 非叶子节点：递归 ----------
			next_to_merge_parser_ids.push_back(info.parser_id_in_parsers);
			if (info.field_id >= schema->fields.size()) {
				continue;  // 跳过无效 field_id
			}
			compaction.new_sstable_doc_metadata.push_back(std::make_pair(info.field_id, (field_value_pos_in_columnar_data_t)info.not_leaf_value));
			compaction.sstable_size += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
			compaction.fa_point_list.push_back(new_sstable_doc_tree_structure_size);
			// 非叶子节点只写 to_root(k=1) mask（文档边界），不再落盘 null_mask（LCA 恒非 null）
			find_lca(compaction, info.field_id, compaction.new_sstable_doc_metadata.size() - 1);

			while (!q.empty() && info.field_id == q.top().field_id && info.not_leaf_value == q.top().not_leaf_value) {
				next_to_merge_parser_ids.push_back(q.top().parser_id_in_parsers);
				q.pop();
			}

			// 递归消耗整棵子树，各源游标（含各 shard 版本游标）返回时已指向下一个兄弟
			merging_tree_with_shard(compaction, parsers, file_ids, next_to_merge_parser_ids, shard_sps,
				shard_base_idx, doc_id, time);

			for (auto& parser_id : next_to_merge_parser_ids) {
				counts[parser_id]--;
				if (counts[parser_id] == 0) {
					continue;
				}
				push_node(parser_id);
			}
		}
	}

	compaction.new_sstable_doc_tree_structure[new_sstable_doc_tree_structure_size] = child_node_count;
}
}
