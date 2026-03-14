#include "BACH/sstable/DocumentSSTableBuilder.h"
#include "BACH/utils/utils.h"
#include <functional>
#include <filesystem>
#include <chrono>

namespace BACH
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
		field_type_include_null_count.resize(schema->fields.size(), 0);
		field_type_include_null_bitmap.resize(schema->fields.size(), std::vector<uint64_t>{});
		document_field_data.resize(schema->fields.size());
		mask_list.resize(schema->fields.size());

	}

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
			csr_list.push_back(0);
		}
		doc_id_list.push_back(entry.doc_id);
		doc_offset_list.push_back(csr_list.size());
	}



	void DocumentSSTableBuilder::Finish()
	{
		writer->flush();
		writer->close();
	}

	// 使用DFS递归遍历单个节点
	void DocumentSSTableBuilder::traverseNode(
		const DocumentEntry& entry,
		size_t node_idx, uint8_t high)
	{

		const TreePointEntry& tree_entry = entry.json_field_pool[node_idx];
		field_type_t field_id = tree_entry.field_type_index;

		csr_list.push_back((node_idx >= entry.json_tree.size()) ? 0 : entry.json_tree[node_idx].size());

		if (node_idx >= entry.json_tree.size() || entry.json_tree[node_idx].empty()) {
			// 叶子节点：提取数据到对应字段
			FieldType field_type = document_schema->fields[field_id].type;

			if (tree_entry.end == (uint16_t)-1) {
				field_type_include_null_count[field_id]++;
			}
			else {
				// 从content中提取字段值
				std::string field_value = entry.content.substr(tree_entry.begin, tree_entry.end - tree_entry.begin);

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
				bitmap.push_back(not_null_flag ? (1 << 63) : 0); 
			}
			else if (not_null_flag){
				bitmap.back() |= (1 << (63 - null_mask_len));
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
					while(fa_point_list[l] != fa_point_list[r]){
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
			if (tree_entry.end == (uint16_t)-1) {
				// 说明这个非叶子节点是null
				field_type_include_null_count[field_id]++;
			}
			else {
				field_type_include_null_count[field_id]++;
				// 根据字段id存入对应的field_value_list位置
				auto& field_pair = document_field_data[field_id];
				std::string uint8_value = std::to_string(tree_entry.begin);
				storeFixedLengthData(field_id, uint8_value, FieldType::UINT8, field_pair.second);	
				singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, field_type_count[field_id]++));
			}
			

			// 计算null掩码
			bool not_null_flag = (tree_entry.end != (uint16_t)-1);
			size_t null_mask_len = (size_t)field_type_include_null_count[field_id] % 64;
			auto &bitmap = field_type_include_null_bitmap[field_id];
			if (null_mask_len == 0) {
				bitmap.push_back(not_null_flag ? (1 << 63) : 0); 
			}
			else if (not_null_flag){
				bitmap.back() |= (1 << (63 - null_mask_len));
			}
			
			// 计算LCA
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) {
				mask_list[field_id].push_back(0);
			} else {
				uint16_t l = prev_same_field_type_pos_in_json_pool[field_id];
				uint16_t r = node_idx;
				uint8_t tree_high = high;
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
					mask_list[field_id].push_back(tree_high);
				} else {
					mask_list[field_id].push_back(dp[(l << 16) + r]);
				}
			}
			prev_same_field_type_pos_in_json_pool[field_id] = node_idx;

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
		if (document_schema->is_update_field[field_id]) {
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
		if (document_schema->is_update_field[field_id]) {
			util::PutFixed(data_buffer, (time_t)0);
		}
	}


	// 获取当前文件位置
	uint64_t DocumentSSTableBuilder::getCurrentFileOffset()
	{
		return writer->getCurrentOffset();
	}

	/* sstable数据格式
		part1: tree_structure, （tree_csr,field_type,field_value_pos_in_columnar_data）三元组形式的list  对doc的json树结构进行行存
		part2: field_k_columnar_data, field_k_mask     对json的每个字段的数据和掩码进行列存
		part3: (doc_id, doc_offset)  list，存储当前sstable每个doc的id和其在part1中的位置 
		part4: (field_count, field_count_include_null, field_offset)  list，存储当前sstable每个字段的个数和其在part2中的位置
		part5: part1, part2, part3, part4的offset + doc_count
	*/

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
		
		for (size_t i = 0; i < csr_list.size(); i++) {
			util::PutFixed(tree_structure_string, csr_list[i]);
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

	// 写入doc_id_list和doc_offset_list
	void DocumentSSTableBuilder::writeDocIdLists()
	{
		std::string buffer;

		doc_count = doc_id_list.size();
		// 写入doc_id_list和doc_offset_list，按照(doc_id[i], doc_offset[i])对挨着写
		for (size_t i = 0; i < doc_id_list.size(); i++) {
			util::PutFixed(buffer, doc_id_list[i]);
			util::PutFixed(buffer, doc_offset_list[i]);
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

	// 这个不管定长还是非定长，都是直接落盘的，因为只落盘的数据部分
	void DocumentSSTableBuilder::writeSingelFieldValue(field_type_t field_id, const std::string& value)
	{
		std::string buffer;
		util::PutFixed(buffer, value);
		if(document_schema->is_update_field[field_id]) {
			util::PutFixed(buffer, (time_t)0);
		}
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
	void DocumentSSTableBuilder::writeNullMaskList(field_type_t field_id, const std::vector<bool>& null_mask)
	{
		std::string buffer;
		size_t size = null_mask.size();
		uint8_t x = 0;
		for (size_t i = 0; i < size; i += 8) {
			uint8_t byte_val = 0;
			size_t bits = std::min(size_t(8), size - i);

			for (size_t b = 0; b < bits; b++) {
				if (null_mask[i + b]) {
					byte_val |= (128 >> b);  // 128 = 1 << 7
				}
			}

			util::PutFixed(buffer, byte_val);
		}
		writer->append(buffer.data(), buffer.size());
	}

	// 落盘mask掩码
	void DocumentSSTableBuilder::writeMaskList(field_type_t field_id, std::vector<uint8_t>& mask_list)
	{
		std::string buffer;

		//  mask_list从1开始读，然后末尾再放个0，也就是把原来的mask_list[0]给移到末尾去了
		mask_list.push_back(0);

		const uint8_t max_depth = document_schema->high[field_id];
		for (uint8_t k = 1; k < max_depth; k++) {
			for (size_t base = 1; base < mask_list.size(); base += 8) {
				uint8_t x = 0;
				size_t end = std::min(static_cast<size_t>(base + 8), mask_list.size());
            
				for (size_t j = base; j < end; j++) {
					if (mask_list[j] < k) {
						x |= (128 >> (j - base));  // 从高位到低位
					}
				}
				
				util::PutFixed(buffer, x);
			}
		}
		writer->append(buffer.data(), buffer.size());
	}
}
