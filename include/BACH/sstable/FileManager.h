#pragma once
#include <algorithm>
#include <condition_variable>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <queue>
#include "BloomFilter.h"
#include "Compaction.h"
#include "BACH/file/FileWriter.h"
#include "BACH/label/LabelManager.h"
#include "BACH/utils/Options.h"
#include "BACH/sstable/SSTableParser.h"
#include "BACH/sstable/SSTableBuilder.h"
#include "BACH/sstable/Version.h"

namespace BACH
{
	class DB;
	class FileManager
	{
	public:
		FileManager() = delete;
		FileManager(const FileManager&) = delete;
		FileManager& operator=(const FileManager&) = delete;
		FileManager(DB* _db);
		~FileManager() = default;

		void AddCompaction(Compaction& compaction);
		VersionEdit* MergeSSTable(Compaction& compaction);
		idx_t GetFileID(
			collection_id_t collection_id, idx_t level, doc_id_t doc_id_b);

	private:
		DB* db;
		std::mutex CompactionCVMutex;
		std::condition_variable CompactionCV;
		std::queue<Compaction> CompactionList;
		std::vector<      //label  通过这个来标识不同的LSM树，每个文档一个lsm树
			std::vector<  //level
			std::vector<  //doc_id_b
			idx_t>>> FileNumList;

		// merging_tree function temporary variables to avoid stack overflow
		std::vector<std::vector<uint8_t>> columnar_data_correspond_parser_id_list; // 不用清理
		std::vector<std::vector<bool>> columnar_data_is_deleted; // 不用清理
		std::vector<field_value_pos_in_columnar_data_t> columnar_data_counts; // 不用清理
		std::vector<tree_structure_t> new_sstable_doc_tree_structure; // 清理
		std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> new_sstable_doc_metadata; // 清理
		std::vector<uint16_t> fa_point_list; // 清理
		std::vector<uint16_t> prev_same_field_type_pos_in_json_pool; // 清理
		std::unordered_map<uint32_t, uint8_t> dp; // 清理
		std::vector<std::vector<uint8_t>> lca_list; // 不用清理
		std::vector<std::vector<bool>> null_mask_list; // 不用清理，true代表掩码1，掩码1代表不是null
		std::shared_ptr<CollectionSchema> collection_schema;

		friend class DB;
	};
}