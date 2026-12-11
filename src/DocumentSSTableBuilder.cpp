#include "BLEND/sstable/DocumentSSTableBuilder.h"
#include "BLEND/utils/utils.h"
#include <functional>
#include <filesystem>
#include <chrono>

namespace BLEND
{
	DocumentSSTableBuilder::DocumentSSTableBuilder(std::shared_ptr<FileWriter> fileWriter, std::shared_ptr<Options> options) :
		writer(fileWriter),
		options(options),
		document_schema(nullptr),
		doc_id_begin(0),
		doc_id_end(0),
		doc_msg_list_offset(0),
		columnar_data_offset(0),
		columnar_data_offset_list_offset(0)
	{
	}

	void DocumentSSTableBuilder::SetSchema(std::shared_ptr<CollectionSchema> schema)
	{
		document_schema = schema;
		field_type_count.resize(schema->fields.size(), 0);
		field_data_len.resize(schema->fields.size(), 0);
		field_type_include_null_count.resize(schema->fields.size(), 0);
		field_type_include_null_bitmap.resize(schema->fields.size(), std::vector<uint64_t>{});
		document_field_data.resize(schema->fields.size());
		mask_list.resize(schema->fields.size());

	}

#if 0 // ===== 废弃死代码(1/3)：旧的「内存态直接构建 SSTable」路径。=====
	// 实际落盘全部走 FileManager 归并 + writeSingel* 系列，本组函数
	// (SetDocIdRange / AddDocument / traverseNode / storeVariableLengthData /
	//  storeFixedLengthData / buildAndWriteRows / buildTreeStructureRow /
	//  buildColumnarDataRow / writeDocIdLists / buildColumnarDataOffsetListRow /
	//  writeRow / writeOffsetsAtEnd / GetSSTableDocBitmap) 已无任何调用方，
	//  且存在 std::string 被当定长序列化、缺 return、自赋值等 bug，暂以 #if 0 封存。
	void DocumentSSTableBuilder::SetDocIdRange(doc_id_t doc_id_begin, doc_id_t doc_id_end)
	{
		doc_id_begin = doc_id_begin;
		doc_id_end = doc_id_end;
	}

	void DocumentSSTableBuilder::AddDocument(DocumentEntry& entry)
	{
		// 使用schema信息初始化字段数据列表
		if (!document_schema) {
			throw std::runtime_error("Schema not set for DocumentSSTableBuilder");
		}

		// 初始化用于单个json串找LCA的数据结构
		fa_point_list.resize(entry.json_field_pool.size(), 0);
		prev_same_field_type_pos_in_json_pool.resize(entry.json_field_pool.size(), 0);
		dp.clear();

		// 遍历json_tree，提取叶子节点数据
		if (!entry.json_tree.empty()) {
			traverseNode(entry, 0, 1); // 初始是0号节点，也就是根，根的高度是1
		}
		else {
			dfs_list.push_back(0);
		}
		doc_id_list.push_back(entry.doc_id);
		doc_offset_list.push_back(dfs_list.size());
		// deleted 文档记录删除时间戳作为墓碑标记；存活文档为 0
		doc_delete_ts_list.push_back(entry.deleted ? entry.timestamp : 0);
	}
#endif // ===== 废弃死代码(1/3) 结束 =====



	void DocumentSSTableBuilder::Finish()
	{
		writer->flush();
		writer->close();
	}

#if 0 // ===== 废弃死代码(2/3)：traverseNode / storeVariableLengthData / storeFixedLengthData =====
	// 使用DFS递归遍历单个节点
	void DocumentSSTableBuilder::traverseNode(
		const DocumentEntry& entry,
		size_t node_idx, uint8_t high)
	{

		const TreePointEntry& tree_entry = entry.json_field_pool[node_idx];
		field_type_t field_id = tree_entry.field_type_index;

		dfs_list.push_back((node_idx >= entry.json_tree.size()) ? 0 : entry.json_tree[node_idx].size());

		if (node_idx >= entry.json_tree.size() || entry.json_tree[node_idx].empty()) {
			// 叶子节点：提取数据到对应字段
			FieldType field_type = document_schema->fields[field_id].type;

			if (tree_entry.end == (uint16_t)-1) {
				field_type_include_null_count[field_id]++;
			}
			else {
				// 从content中提取字段值（覆盖层会沿 slice_owner 取旧版本值）
				std::string field_value = entry.read_leaf_value(tree_entry);

				// 根据字段id存入对应的field_value_list位置
				auto& field_pair = document_field_data[field_id];

				switch (field_type) {
					case FieldType::STRING:
					case FieldType::ARRAY:
					case FieldType::BINARY:
						storeVariableLengthData(field_id, field_value, field_pair);
						break;
					case FieldType::INT64:
						storeFixedLengthData(field_id, field_value, FieldType::INT64, field_pair.second);
						break;
					case FieldType::INT32:
						storeFixedLengthData(field_id, field_value, FieldType::INT32, field_pair.second);
						break;
					case FieldType::DOUBLE:
						storeFixedLengthData(field_id, field_value, FieldType::DOUBLE, field_pair.second);
						break;
					case FieldType::BOOL:
						storeFixedLengthData(field_id, field_value, FieldType::BOOL, field_pair.second);
						break;
					case FieldType::TIMESTAMP:
						storeFixedLengthData(field_id, field_value, FieldType::TIMESTAMP, field_pair.second);
						break;
					case FieldType::UINT8:
						storeFixedLengthData(field_id, field_value, FieldType::UINT8, field_pair.second);
						break;
				}

				field_type_include_null_count[field_id]++;
				singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, field_type_count[field_id]++));
			}

			// 计算null掩码
			bool not_null_flag = (tree_entry.end != (uint16_t)-1);
			size_t null_mask_len = (size_t)field_type_include_null_count[field_id] % 64;
			auto &bitmap = field_type_include_null_bitmap[field_id];
			if (null_mask_len == 0) {
				bitmap.push_back(not_null_flag ? (1ULL << 63) : 0);
			}
			else if (not_null_flag){
				bitmap.back() |= (1ULL << (63 - null_mask_len));
			}

			// 计算LCA
			// 如果field_id对应的字段有k个属性值，则mask_list.size() == k
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) { // 如果之前没有这个字段类型，说明上个此字段类型在前面的其他json串中
				mask_list[field_id].push_back(0);
			} else {
				uint16_t l = prev_same_field_type_pos_in_json_pool[field_id];
				uint16_t r = node_idx;
				uint8_t tree_high = high;
				l = fa_point_list[l];
				r = fa_point_list[r];
				tree_high--;
				if (l == r) {
					mask_list[field_id].push_back(tree_high);
				} else if (dp.find((l << 16) + r) == dp.end()) {
					auto x = (l << 16) + r;
					// 攀爬到【节点本身】相等处即为 LCA，此时 tree_high 恰为 LCA 层级(high)。
					// 旧实现攀爬到【父节点】相等即停止，tree_high 比真实 LCA 层级大 1
					// （off-by-one），会在嵌套非顶层组 LCA 的 level mask 处丢失 run-end。
					while(l != r){
						l =	fa_point_list[l];
						r = fa_point_list[r];
						tree_high--;
					}
					dp[x] = tree_high;
					mask_list[field_id].push_back(tree_high);
				} else {
					mask_list[field_id].push_back(dp[(l << 16) + r]);
				}
			}
			prev_same_field_type_pos_in_json_pool[field_id] = node_idx;

	} else {
		// 非叶子节点：递归遍历子节点
		// 新方案：非叶子节点不再写入列存，主键值直接内联到三元组的 second 字段中
		// 非叶子节点不会出现null，所以不需要null_mask和level_mask
		if (node_idx == 0) {
			// 根节点，second存0占位（doc_id由Part3存储）
			singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, (uint32_t)0));
		} else {
			// 非叶子节点的主键值(uint32_t)直接内联存储
			uint32_t primary_key_value = static_cast<uint32_t>(tree_entry.begin);
			singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, primary_key_value));
		}

		for (uint16_t child_idx : entry.json_tree[node_idx]) {
			fa_point_list[child_idx] = node_idx;
			traverseNode(entry, child_idx, high + 1);
		}
	}
	}

	// 存储变长数据（offset + data）
	uint16_t DocumentSSTableBuilder::storeVariableLengthData(
		field_type_t field_id,
		const std::string& value,
		std::pair<std::string, std::string>& field_pair)
	{
		// field_pair.first: offset信息，第i块数据范围为 [field_pair.first[i-1],field_pair.first[i])
		// field_pair.second: 实际数据

		util::PutFixed(field_pair.second, value);  // 追加数据
		if (true) {
			util::PutFixed(field_pair.second, (time_t)0);
		}
		sstable_offset_t current_offset = static_cast<sstable_offset_t>(field_pair.second.size());
		util::PutFixed(field_pair.first, current_offset);  // 记录offset


	}

	// 存储定长数据
	uint16_t DocumentSSTableBuilder::storeFixedLengthData(
		field_type_t field_id,
		const std::string& value,
		FieldType type,
		std::string& data_buffer)
	{
		switch (type) {
			case FieldType::INT64: {
				int64_t int64_val = std::stoll(value);
				util::PutFixed(data_buffer, int64_val);
				break;
			}
			case FieldType::INT32: {
				int32_t int32_val = std::stoi(value);
				util::PutFixed(data_buffer, int32_val);
				break;
			}
			case FieldType::DOUBLE: {
				double double_val = std::stod(value);
				util::PutFixed(data_buffer, double_val);
				break;
			}
			case FieldType::BOOL: {
				bool bool_val = (value == "true");
				util::PutFixed(data_buffer, bool_val);
				break;
			}
			case FieldType::TIMESTAMP: {
				int64_t timestamp_val = std::stoll(value);
				util::PutFixed(data_buffer, timestamp_val);
				break;
			}
			case FieldType::UINT8: {
				uint8_t uint8_val = std::stoul(value);
				util::PutFixed(data_buffer, uint8_val);
				break;
			}
		}
		if (true) {
			util::PutFixed(data_buffer, (time_t)0);
		}
	}
#endif // ===== 废弃死代码(2/3) 结束 =====


	// 获取当前文件位置（仍被 FileManager 使用，保留）
	uint64_t DocumentSSTableBuilder::getCurrentFileOffset()
	{
		return writer->getCurrentOffset();
	}

	/* sstable数据格式
		part1: tree_structure, （tree_dfs,field_type,field_value_pos_in_columnar_data）三元组形式的list  对doc的json树结构进行行存
		part2: field_k_columnar_data, field_k_mask     对json的每个字段的数据和掩码进行列存
		part3: (doc_id, doc_offset)  list，存储当前sstable每个doc的id和其在part1中的位置 
		part4: (field_count, field_count_include_null, field_offset)  list，存储当前sstable每个字段的个数和其在part2中的位置
		part5: part1, part2, part3, part4的offset + doc_count
	*/

#if 0 // ===== 废弃死代码(3/3)：buildAndWriteRows / buildTreeStructureRow / buildColumnarDataRow / writeDocIdLists / buildColumnarDataOffsetListRow / writeRow / writeOffsetsAtEnd / GetSSTableDocBitmap =====
	// 构建并写入数据
	void DocumentSSTableBuilder::buildAndWriteRows()
	{

		// 1. 落盘tree_structure行，part1
		// tree_structure_offset = getCurrentFileOffset();
		writeRow(buildTreeStructureRow());

		// 2. 落盘字段的列存数据和掩码
		columnar_data_offset = getCurrentFileOffset();
		writeRow((buildColumnarDataRow()));

		// 3. 落盘doc_id_list和doc_offset_list
		doc_msg_list_offset = getCurrentFileOffset();
		writeDocIdLists();

		// 4. 落盘列存数据的offset
		columnar_data_offset_list_offset = getCurrentFileOffset();
		writeRow(buildColumnarDataOffsetListRow());

		// 5. 在文件最后把各行的offset都写上，并写入doc_count
		writeOffsetsAtEnd();

		writer->flush();
	}

	// 构建树状结构存储行
	std::string DocumentSSTableBuilder::buildTreeStructureRow()
	{
		std::string tree_structure_string;
		
		for (size_t i = 0; i < dfs_list.size(); i++) {
			util::PutFixed(tree_structure_string, dfs_list[i]);
			util::PutFixed(tree_structure_string, singel_json_field_type_and_pos_in_columnar_data[i].first);
			util::PutFixed(tree_structure_string, singel_json_field_type_and_pos_in_columnar_data[i].second);
		}

		return tree_structure_string;
	}

	// 构建列式数据存储行，落盘数据和掩码 (offset(变长有，定长这部分没有), data + 删除标记(每个数据都有一个time_t类型的删除标记), null_mask, 对各层的mask)
	std::string DocumentSSTableBuilder::buildColumnarDataRow()
	{
		std::string columnar_row;

		// 先写入数据的偏移信息（如果是定长则不需要），再写入每个字段的数据，pair的两个字符串挨着落盘(变长,first为offset,second为data;定长,first为空，second为data)
		// 再写入这个字段对应的mask
		for (size_t i = 0; i < document_field_data.size(); i++) {
			
			// 非叶子节点字段不再有列存数据，直接跳过
			if (!document_schema->is_leaf[i]) {
				field_data_len[i] = 0;
				field_type_offset_list.push_back(columnar_row.size());
				continue;
			}

			// 以下只处理叶子字段

			// 写入实际数据，对于变长字段，实际数据就是data部分，不包含offset
			util::PutFixed(columnar_row, document_field_data[i].second);
			field_data_len[i] = document_field_data[i].second.size();

			// 写入offset信息，只有变长数据存在offset，定长数据offset是空的
			util::PutFixed(columnar_row, document_field_data[i].first);


			// 写入这个字段对应的null掩码
			for (size_t j = 0; j < field_type_include_null_bitmap[i].size(); j++) {
				util::PutFixed(columnar_row, field_type_include_null_bitmap[i][j]);
			}

			// 写入这个字段对应的mask
			uint64_t x = 0; // 用于将mask转成bitmap,x每到64则写入一个uint64_t,同时x清空
			size_t count = 0;

			// mask_list从1开始读，然后末尾再放个0，也就是把原来的mask_list[0]给移到末尾去了
			mask_list[i].push_back(0);

			for (uint8_t k = 1; k < document_schema->high[i]; k++) {
				for (size_t j = 1; j < mask_list[i].size(); j++) {
					x |= (mask_list[i][j] < k);
					count++;
					if (count == 64) {
						util::PutFixed(columnar_row, x);
						x = 0;
						count = 0;
					}
					else {
						x <<= 1;
					}
				}
			}
			if(count != 0) {
				x <<= 63 - count;
				util::PutFixed(columnar_row, x);
			}

			field_type_offset_list.push_back(columnar_row.size());
		}

		return columnar_row;
	}
#endif // ===== 废弃死代码(3/3) 结束（以下 4 个方法仍被 FileManager 归并落盘路径使用）=====

	// 写入doc_id_list和doc_offset_list
	void DocumentSSTableBuilder::writeDocIdLists()
	{
		std::string buffer;

		doc_count = doc_id_list.size();
		// 写入 doc 元数据，按 (doc_id[i], doc_offset[i], delete_ts[i]) 三元组挨着写。
		// delete_ts == 0 表示存活文档；> 0 表示 doc 级墓碑（删除时间戳）。
		for (size_t i = 0; i < doc_id_list.size(); i++) {
			util::PutFixed(buffer, doc_id_list[i]);
			util::PutFixed(buffer, doc_offset_list[i]);
			time_t del_ts = (i < doc_delete_ts_list.size()) ? doc_delete_ts_list[i] : 0;
			util::PutFixed(buffer, del_ts);
		}

		// 直接写入文件
		writer->append(buffer.data(), buffer.size());
	}

	// 写入列存数据的offset_list
	std::string DocumentSSTableBuilder::buildColumnarDataOffsetListRow()
	{
		std::string columnar_data_offset_list_row;
		// 写入每个列存字段的数据个数,例如整个文件经过列存后，字段k的数据个数为field_type_count[k] (不包含null)
		// 写入每个列存字段的数据部分的长度，主要是为了变长数据存的，定长数据就是【sizeof(time_t)(如果有删除标记的话) + sizeof(type)】*field_type_count[i]，而变长数据就是变长数据的数据部分长度（如果有删除标记也包括删除标记）
		// 写入每个列存字段包含null的数据个数，掩码和null掩码的长度都是这个
		// 写入每个列存字段的offset,例如字段k的文件存放位置则为[columnar_data_offset_ + field_type_offset_list[k-1],columnar_data_offset_ + field_type_offset_list[k])
		for (size_t i = 0; i < field_type_offset_list.size(); i++) {
			util::PutFixed(columnar_data_offset_list_row, field_type_count[i]);
			util::PutFixed(columnar_data_offset_list_row, field_data_len[i]);
			util::PutFixed(columnar_data_offset_list_row, field_type_include_null_count[i]);
			util::PutFixed(columnar_data_offset_list_row, field_type_offset_list[i]);
		}
		return columnar_data_offset_list_row;
	}

	// 写入一行数据
	void DocumentSSTableBuilder::writeRow(const std::string& row_data)
	{
		writer->append(row_data.data(), row_data.size());
	}

	// 在文件最后写入各行的offset
	void DocumentSSTableBuilder::writeOffsetsAtEnd()
	{
		std::string offset_buffer;

		// 写入各行的offset
		util::PutFixed(offset_buffer, columnar_data_offset);
		util::PutFixed(offset_buffer, doc_msg_list_offset);
		util::PutFixed(offset_buffer, columnar_data_offset_list_offset);

		// 将doc_count写入，doc_count为当前sstable中的doc个数
		util::PutFixed(offset_buffer, doc_count);

		writer->append(offset_buffer.data(), offset_buffer.size());
	}

#if 0 // ===== 废弃死代码：GetSSTableDocBitmap（无调用方）=====
	sul::dynamic_bitset<>* DocumentSSTableBuilder::GetSSTableDocBitmap()
	{
		// 找到最大的doc_id，以便正确设置bitmap的大小
		doc_id_t max_doc_id = doc_id_list.back(); 
		// for (size_t i = 0; i < doc_id_list.size(); i++) {
		// 	if (doc_id_list[i] > max_doc_id) {
		// 		max_doc_id = doc_id_list[i];
		// 	}
		// }

		// 创建bitmap，大小为max_doc_id + 1
		auto bitmap = new sul::dynamic_bitset<>(max_doc_id + 1);
		for (size_t i = 0; i < doc_id_list.size(); i++) {
			bitmap->set(doc_id_list[i]);
		}
		return bitmap;
	}
#endif // ===== 废弃死代码(3/3) 结束 =====


	// 落盘compaction后的sstable信息 ---- 传入一个json串的tree_structure和metadata，落盘到sstable中
	void DocumentSSTableBuilder::writeSingelJsonTreeStructure(std::vector<tree_structure_t>& doc_tree_structure, std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>>& doc_metadata)
	{
		std::string buffer;
		for (size_t i = 0; i < doc_tree_structure.size(); i++) {
			util::PutFixed(buffer, doc_tree_structure[i]);
			util::PutFixed(buffer, doc_metadata[i].first);
			util::PutFixed(buffer, doc_metadata[i].second);
		}
		writer->append(buffer.data(), buffer.size());
	}

	// 这个不管定长还是非定长，都是直接落盘的，因为只落盘的数据部分。
	// 落盘格式固定为：[原始值字节][time_t(0)]。
	// 注意：value 已经是 serializeFieldValue 产生的「原始字节串」（定长是二进制，
	// 变长是字符串内容本身），所以必须按字节直接追加 value 的内容，
	// 不能用 util::PutFixed(buffer, value)（那会把 sizeof(std::string) 个对象头字节写进去）。
	// 末尾必须补一个 time_t(0)，以匹配归并时的长度/偏移记账（+= value.size()+sizeof(time_t)）
	// 以及读取路径对每个 cell 末尾 time_t 的剥离逻辑。
	void DocumentSSTableBuilder::writeSingelFieldValue(field_type_t field_id, const std::string& value)
	{
		std::string buffer;
		buffer.append(value.data(), value.size());
		util::PutFixed(buffer, (time_t)0);
		writer->append(buffer.data(), buffer.size());
	}

	// 落盘变长数据的offset列表
	void DocumentSSTableBuilder::writeVariableLengthDataOffsetList(field_type_t field_id, const std::vector<sstable_offset_t>& offset_list)
	{
		std::string buffer;
		for (size_t i = 0; i < offset_list.size(); i++) {
			util::PutFixed(buffer, offset_list[i]);
		}
		writer->append(buffer.data(), buffer.size());
	}

	// 落盘null掩码
	// 方案A：按 uint64 组落盘，MSB 优先（entry i 落在第 i/64 组的 bit(63 - i%64)），
	// 与 force-flush 路径 field_type_include_null_bitmap 以及读侧 getNextValueIsNull 完全对齐
	void DocumentSSTableBuilder::writeNullMaskList(field_type_t field_id, const std::vector<bool>& null_mask)
	{
		std::string buffer;
		size_t size = null_mask.size();
		for (size_t i = 0; i < size; i += 64) {
			uint64_t group = 0;
			size_t bits = std::min(size_t(64), size - i);

			for (size_t b = 0; b < bits; b++) {
				if (null_mask[i + b]) {
					group |= (1ULL << (63 - b));  // 从高位到低位，entry 0 -> bit 63
				}
			}

			util::PutFixed(buffer, group);
		}
		writer->append(buffer.data(), buffer.size());
	}

	// 落盘mask掩码
	// 方案A：与 buildColumnarDataRow 的 mask 落盘完全一致——
	// 把 (k, j) 两层遍历产生的比特流按 uint64 组、MSB 优先【连续】打包
	//（组大小 64、跨 k 不做字节对齐重置、b0 落在 bit63、尾组左对齐）
	void DocumentSSTableBuilder::writeMaskList(field_type_t field_id, std::vector<uint8_t>& mask_list)
	{
		std::string buffer;

		//  mask_list从1开始读，然后末尾再放个0，也就是把原来的mask_list[0]给移到末尾去了
		mask_list.push_back(0);

		uint64_t x = 0; // 用于将mask转成bitmap,x每到64则写入一个uint64_t,同时x清空
		size_t count = 0;

		// 叶子：写各层 level mask（k=1..high-1）。
		// 非叶子：只需 to_root(k=1) 一层文档边界 mask，强制 max_depth=2 使 k=1 恒被写出
		//（顶层 group 的 high 可能为 1，若用 high 则循环不执行、mask 缺失，导致读侧错位）。
		const uint8_t max_depth = document_schema->is_leaf[field_id]
			? document_schema->high[field_id]
			: (uint8_t)2;
		for (uint8_t k = 1; k < max_depth; k++) {
			for (size_t j = 1; j < mask_list.size(); j++) {
				x |= (mask_list[j] < k);
				count++;
				if (count == 64) {
					util::PutFixed(buffer, x);
					x = 0;
					count = 0;
				}
				else {
					x <<= 1;
				}
			}
		}
		if (count != 0) {
			x <<= 63 - count;
			util::PutFixed(buffer, x);
		}

		writer->append(buffer.data(), buffer.size());
	}
}
