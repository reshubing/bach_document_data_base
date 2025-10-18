#include "BACH/sstable/DocumentSSTableBuilder.h"
#include "BACH/utils/utils.h"
#include <functional>
#include <filesystem>
#include <chrono>

namespace BACH
{
	DocumentSSTableBuilder::DocumentSSTableBuilder(std::shared_ptr<FileWriter> _fileWriter, std::shared_ptr<Options> _options) :
		writer(_fileWriter),
		options(_options),
		document_schema_(nullptr),
		doc_id_begin_(0),
		doc_id_end_(0),
		// doc_id_list_offset_(0),
		tree_structure_offset_(0),
		metadata_offset_(0),
		columnar_data_offset_(0),
		mask_offset_(0),
		feature_offset_(0)
	{
	}

	void DocumentSSTableBuilder::SetSchema(std::shared_ptr<CollectionSchema> schema)
	{
		document_schema_ = schema;
		document_field_type_count_.resize(schema->fields.size(), 0);
		document_field_data_.resize(schema->fields.size());
		mask_list.resize(schema->fields.size());

	}

	void DocumentSSTableBuilder::SetDocIdRange(doc_id_t doc_id_begin, doc_id_t doc_id_end)
	{
		doc_id_begin_ = doc_id_begin;
		doc_id_end_ = doc_id_end;
	}

	void DocumentSSTableBuilder::AddDocument(const DocumentEntry& entry)
	{
		// 使用schema信息初始化字段数据列表
		if (!current_schema_) {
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
		uint16_t field_id = tree_entry.field_type_index;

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

			singel_json_field_type_and_pos_in_columnar_data_.push_back(std::make_pair(field_id, document_field_type_count_[field_id]++));

			// 计算LCA	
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
			singel_json_field_type_and_pos_in_columnar_data_.push_back(std::make_pair(field_id, 0)); // 0说明这个字段是group类字段，无数据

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

	// 写入doc_id_list和doc_offset_list
	void DocumentSSTableBuilder::writeDocIdLists()
	{
		std::string buffer;

		// 写入doc_id_list的大小
		uint32_t doc_id_count = static_cast<uint32_t>(doc_id_list.size());
		// util::PutFixed(buffer, doc_id_count);
		// doc_id_count直接写到filemetadata中

		// 写入doc_id_list和doc_offset_list，按照(doc_id[i], doc_offset[i])对挨着写
		for (size_t i = 0; i < doc_id_count; i++) {
			util::PutFixed(buffer, doc_id_list[i]);
			util::PutFixed(buffer, doc_offset_list[i]);
		}

		// 直接写入文件
		writer->append(buffer.data(), buffer.size());
	}

	// 构建并写入数据
	void DocumentSSTableBuilder::buildAndWriteRows()
	{
		// 1. 先落盘doc_id_list和doc_offset_list，记录offset
		// doc_id_list_offset_ = getCurrentFileOffset(); // 永远是0
		writeDocIdLists();

		// 2. 落盘TreeStructure行，也就是csr_list
		tree_structure_offset_ = getCurrentFileOffset();
		writeRow(buildTreeStructureRow());

		// 3. 落盘MetadataRow行，也就是single_json_field_type_and_pos_in_columnar_data_
		metadata_offset_ = getCurrentFileOffset();
		writeRow(buildMetadataRow());

		// 4. 落盘ColumnarData行，也就是document_field_data_（pair的两个字符串挨着落盘）
		columnar_data_offset_ = getCurrentFileOffset();
		writeRow(buildColumnarDataRow());

		// 5. 落盘Mask行，直接落盘mask_list
		mask_offset_ = getCurrentFileOffset();
		writeRow(buildMaskRow());

		// 6. FeatureRow现在没有，但是记录offset，做个todo
		feature_offset_ = getCurrentFileOffset();
		writeRow(buildFeatureRow()); // 这个函数里会记录TODO

		// 7. 在文件最后把各行的offset都写上，包括doc_id_list的offset
		writeOffsetsAtEnd();
	}

	// 构建树状结构存储行
	std::string DocumentSSTableBuilder::buildTreeStructureRow()
	{
		std::string tree_row;
		
		for (uint16_t csr : csr_list) {
			util::PutFixed(tree_row, csr);
		}

		return tree_row;
	}

	// 构建字段元数据行
	std::string DocumentSSTableBuilder::buildMetadataRow()
	{
		std::string metadata_row;

		// 写入single_json_field_type_and_pos_in_columnar_data_
		for (const auto& pair : singel_json_field_type_and_pos_in_columnar_data_) {
			util::PutFixed(metadata_row, pair.first);  // field_type
			util::PutFixed(metadata_row, pair.second); // pos_in_columnar_data
		}

		return metadata_row;
	}

	// 构建列式数据存储行
	std::string DocumentSSTableBuilder::buildColumnarDataRow()
	{
		std::string columnar_row;

		// 先写入每个列存字段的数据个数，再写入每个字段的数据，pair的两个字符串挨着落盘(变长,first为offset,second为data;定长,first为空，second为data)
		for (auto& field_pair : document_field_data_) {
			// 直接写入第一个字符串（offset信息）
			util::PutFixed(columnar_row, field_pair.first);

			// 直接写入第二个字符串（实际数据）
			util::PutFixed(columnar_row, field_pair.second);

			field_type_offset_list.push_back(columnar_row.size());
		}

		return columnar_row;
	}

	// 构建字段掩码行
	std::string DocumentSSTableBuilder::buildMaskRow()
	{
		std::string mask_row;

		// 根据mask_list生成掩码，｜字段1对高度0的掩码｜字段1对高度1的掩码｜...｜字段1对高度high[1]-1的掩码｜字段2对高度0的掩码｜字段2对高度1的掩码｜...｜字段2对高度high[2]-1的掩码｜...｜字段i对高度0的掩码｜字段i对高度1的掩码｜...｜字段i对高度high[i]-1的掩码｜
		for (int i = 0; i < mask_list.size(); i++) {
			for (uint8_t j = 0; j < mask_list[i].size(); j++) {
				for (uint8_t k = 0; k < schema->high[i]; k++) {
					if (k == mask_list[i][j]) {
						util::PutFixed(mask_row, '1');
					} else {
						util::PutFixed(mask_row, '0');
					}
				}
			}
		}

		return mask_row;
	}

	// 构建字段特征行（TODO）
	std::string DocumentSSTableBuilder::buildFeatureRow()
	{
		std::string feature_row;
		// TODO: 实现字段特征统计，暂时写入空数据

		return feature_row;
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
		// util::PutFixed(offset_buffer, doc_id_list_offset_); // doc_id_list_offset_一定是0
		util::PutFixed(offset_buffer, tree_structure_offset_);
		util::PutFixed(offset_buffer, metadata_offset_);
		util::PutFixed(offset_buffer, columnar_data_offset_);
		util::PutFixed(offset_buffer, mask_offset_);
		util::PutFixed(offset_buffer, feature_offset_);

		// 写入每个列存字段的数据个数,例如整个文件经过列存后，字段k的数据个数为document_field_type_count_[k]
		for (auto& document_field_count : document_field_type_count_) {
			util::PutFixed(offset_buffer, document_field_count);
		}

		// 写入每个列存字段的offset,例如字段k的文件存放位置则为[columnar_data_offset_ + field_type_offset_list[k-1],columnar_data_offset_ + field_type_offset_list[k])
		for (auto& field_type_offset : field_type_offset_list) {
			util::PutFixed(offset_buffer, field_type_offset);
		}

		writer->append(offset_buffer.data(), offset_buffer.size());
	}

	// 生成SSTable文件路径
	std::string DocumentSSTableBuilder::GenerateSSTableFilePath(
		std::shared_ptr<DocumentShard> shard,
		const DocumentCollectionManager& collection_manager,
		std::shared_ptr<Options> options)
	{
		// 获取集合名称
		auto collection = collection_manager.get_collection(shard->collection_id);
		std::string collection_name = collection ? collection->name : "unknown";

		// 创建存储目录
		std::string base_dir = options->STORAGE_DIR + "/docs_sstables";
		std::filesystem::create_directories(base_dir);

		// 获取毫秒级时间戳
		auto now = std::chrono::system_clock::now();
		auto duration = now.time_since_epoch();
		auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();

		// 生成文件名：collection_name_shard_id_level_timestamp.sst
		std::stringstream ss;
		ss << base_dir << "/" << collection_name << "_"
		   << shard->shard_id << "_0_" << milliseconds << ".sst";

		return ss.str();
	}
}
