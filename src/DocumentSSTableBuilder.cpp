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
		columnar_data_offset_list_offset(0),
		doc_id_list_offset(0)
	{
	}

	void DocumentSSTableBuilder::SetSchema(std::shared_ptr<CollectionSchema> schema)
	{
		document_schema = schema;
		field_type_count.resize(schema->fields.size(), 0);
		document_field_data.resize(schema->fields.size());
		mask_list.resize(schema->fields.size());

	}

	void DocumentSSTableBuilder::SetDocIdRange(doc_id_t doc_id_begin, doc_id_t doc_id_end)
	{
		doc_id_begin = doc_id_begin;
		doc_id_end = doc_id_end;
	}

	void DocumentSSTableBuilder::AddDocument(const DocumentEntry& entry)
	{
		// 使用schema信息初始化字段数据列表
		if (!current_schema) {
			throw std::runtime_error("Schema not set for DocumentSSTableBuilder");
		}

		// 初始化用于单个json串找LCA的数据结构
		fa_point_list.resize(entry.json_field_pool.size(), 0);
		prev_same_field_type_pos_in_json_pool.resize(entry.json_field_pool.size(), 0);
		dp.clear();

		// 遍历json_tree，提取叶子节点数据
		if (!entry.json_tree.empty()) {
			traverseNode(entry, 0, 0);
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
			size_t field_type = current_schema_->fields[field_id].type;

			// 从content中提取字段值
			std::string field_value = entry.content.substr(tree_entry.begin, tree_entry.end - tree_entry.begin);

			// 根据字段id存入对应的field_value_list位置
			auto& field_pair = document_field_data_[field_id];

			switch (field_type) {
				case FieldType::STRING:
				case FieldType::ARRAY:
				case FieldType::BINARY:
					storeVariableLengthData(field_value, field_pair);
					break;
				case FieldType::INT64:
					storeFixedLengthData(field_value, FieldType::INT64, field_pair);
					break;
				case FieldType::INT32:
					storeFixedLengthData(field_value, FieldType::INT32, field_pair);
					break;
				case FieldType::DOUBLE:
					storeFixedLengthData(field_value, FieldType::DOUBLE, field_pair);
					break;
				case FieldType::BOOL:
					storeFixedLengthData(field_value, FieldType::BOOL, field_pair);
					break;
				case FieldType::TIMESTAMP:
					storeFixedLengthData(field_value, FieldType::TIMESTAMP, field_pair);
					break;
			}

			singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, field_type_count[field_id]++));

			// 计算LCA	
			if (!document_schema->is_filter_field[field_id]) { // 如果不是过滤字段，就不需要加掩码
				continue;
			}
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) {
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
				} else if (dp.find(l << 16 + r) == dp.end()) {
					while(fa_point_list[l] != fa_point_list[r]){
						l =	fa_point_list[l];
						r = fa_point_list[r];
						tree_high--;
					}
					dp[l << 16 + r] = tree_high - 1;
					mask_list[field_id].push_back(tree_high - 1);
				} else {
					mask_list[field_id].push_back(dp[l << 16 + r]);
				}
			}
			prev_same_field_type_pos_in_json_pool[field_id] = node_idx;

		} else {
			// 非叶子节点：递归遍历子节点
			singel_json_field_type_and_pos_in_columnar_data.push_back(std::make_pair(field_id, 0)); // 0说明这个字段是group类字段，无数据

			if (!document_schema->is_filter_field[field_id]) { // 如果不是过滤字段，就不需要加掩码
				continue;
			}
			if (prev_same_field_type_pos_in_json_pool[field_id] == 0) {
				mask_list[field_id].push_back(0);
			} else {
				uint16_t l = prev_same_field_type_pos_in_json_pool[field_id];
				uint16_t r = node_idx;
				uint8_t tree_high = high;
				if (dp.find(l << 16 + r) == dp.end()) {
					while(fa_point_list[l] != fa_point_list[r]){
						l =	fa_point_list[l];
						r = fa_point_list[r];
						tree_high--;
					}
					dp[prev_same_field_type_pos_in_json_pool[field_id] << 16 + node_idx] = tree_high - 1;
					mask_list[field_id].push_back(tree_high - 1);
				} else {
					mask_list[field_id].push_back(dp[prev_same_field_type_pos_in_json_pool[field_id] << 16 + node_idx]);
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
		const std::string& value,
		std::pair<std::string, std::string>& field_pair)
	{
		// field_pair.first: offset信息，第i块数据范围为 [field_pair.first[i-1],field_pair.first[i])
		// field_pair.second: 实际数据

		util::PutFixed(field_pair.second, value);  // 追加数据

		uint32_t current_offset = static_cast<uint32_t>(field_pair.second.size());
		util::PutFixed(field_pair.first, current_offset);  // 记录offset


	}

	// 存储定长数据
	uint16_t DocumentSSTableBuilder::storeFixedLengthData(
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
		part4: (field_count, field_offset)  list，存储当前sstable每个字段的个数和其在part2中的位置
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

	// 构建列式数据存储行
	std::string DocumentSSTableBuilder::buildColumnarDataRow()
	{
		std::string columnar_row;

		// 先写入每个列存字段的数据个数，再写入每个字段的数据，pair的两个字符串挨着落盘(变长,first为offset,second为data;定长,first为空，second为data)
		// 再写入这个字段对应的mask
		for (size_t i = 0; i < document_field_data_.size(); i++) {
			// 直接写入第一个字符串（offset信息）
			util::PutFixed(columnar_row, document_field_data_[i].first);

			// 直接写入第二个字符串（实际数据）
			util::PutFixed(columnar_row, document_field_data_[i].second);

			// 如果这个字段不是过滤字段，就不需要写入掩码
			if (!document_schema->is_filter_field[i]) {
				continue;
			}

			// 写入这个字段对应的mask
			uint8_t x = 0; // 用于将mask转成bitmap,每个char存8个mask，所以x每到8则写入一个char,同时x清空
			int count = 0;
			for (uint8_t k = 0; k < schema->high[i]; k++) {
				for (size_t j = 0; j < mask_list[i].size(); j++) {
					x |= (mask_list[i][j] == k);
					count++;
					if (count == 8) {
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
				x <<= 7 - count;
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
		// 写入每个列存字段的数据个数,例如整个文件经过列存后，字段k的数据个数为field_type_count[k]
		// 写入每个列存字段的offset,例如字段k的文件存放位置则为[columnar_data_offset_ + field_type_offset_list[k-1],columnar_data_offset_ + field_type_offset_list[k])	
		for (size_t i = 0; i < field_type_offset_list.size(); i++) {
			util::PutFixed(columnar_data_offset_list_row, field_type_count[i]);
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
		auto bitmap = new sul::dynamic_bitset<>();
		for (size_t i = 0; i < doc_id_list.size(); i++) {
			bitmap->set(doc_id_list[i]);
		}
		return bitmap;
	}
}
