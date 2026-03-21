#pragma once

#include "DB.h"
#include "BACH/sstable/DocumentSSTableParser.h"
#include "BACH/utils/types.h"
#include <vector>
#include <map>
#include <functional>

namespace BACH
{
	// Type alias for compatibility
	using Collection = DocumentCollection;
	// 查询条件定义
	template<typename T>
	struct QueryCondition {
		field_type_t field_id;
		ValueFilter<T> filter;

		QueryCondition(field_type_t fid, ValueFilterType filter_type, T value)
			: field_id(fid), filter{filter_type, value} {}
	};

	// 磁盘层在lca的查询结果，每层一个
	struct DiskLcaResult {
		/*	对于doc_ids:
			(doc_id, index_in_sstable)，这些doc_id是预处理的在内存和磁盘有交集的doc_id集合，
			index_in_sstable是这个doc_id在其sstable中所处的位置，通过这个位置可以在parser中获取对应的信息，也可以在bitmap中找到其对应的bit范围
			index_in_sstable以0开始计数，例如doc_id 10 在sstable中是第5个，则index_in_sstable为4

			parser_ids: (parser_id, parser_range_for_doc_ids) 
			pair.first是parsers的id(指示用了parsers中的哪一个parser)，
			pair.second是该parser在doc_ids中存在的最大的doc_id在doc_ids中的位置，即doc_ids中的[parser_ids[i-1].second,parser_ids[i].second)范围内的doc_id都是属于parser_ids[i].first对应的parser的


			bitmap_lca和bitmap_lca_to_root都是位图形式存储的lca节点信息，是包含整个sstable中所有文档的lca节点信息的，不只有doc_ids中的那些文档

			例如 ： 
			在sstable中doc_list是 [1 3 7] [11 12] [14 18] 分别属于3个parser
			DiskQueryResult中的doc_ids是 (1,0) (7,2) (12,1) (18,1)  ，其中（1，0）代表的是 doc_id 1 在parser 0 的sstable中是第0个文档，doc_id 12 在parser 1 的sstable中是第1个文档，以此类推
			parser_ids是 (0,2) (1,3) (2,4) ，代表的是 doc_ids中的[0,2)范围内的doc_id属于parser 0，[2,3)范围内的doc_id属于parser 1，[3,4)范围内的doc_id属于parser 2	
			即 doc_id 1 和 doc_id 7 属于 parser 0， doc_id 12 属于 parser 1， doc_id 18 都属于 parser 2
		*/
		std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids; 
    	std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids;
		size_t parser_ids_index = 0; // 当前遍历到parser_ids中的第几个了
		std::vector<std::vector<uint64_t>> bitmap_lca; // 每个parser的lca的bitmap
		std::vector<std::vector<uint64_t>> bitmap_lca_to_root; // 每个parser的lca到root的mask掩码
		std::vector<std::vector<uint64_t>> bitmap_lca_null_mask; // 每个parser的lca的null掩码
		size_t bitmap_lca_to_root_index = 0; // 当前遍历到第几个bitmap_lca_to_root中的值了
		size_t bitmap_lca_to_root_index_in_uint64 = 0; // 当前遍历到bitmap_lca_to_root[bitmap_lca_to_root_index]中的uint64_t的第几比特位置了
		size_t one_num_in_bitmap_lca_null_mask = 0; // 遍历到当前(bitmap_lca_to_root_index, bitmap_lca_to_root_index_in_uint64)位置为止，在bitmap_lca_null_mask中1的个数
		std::vector<std::shared_ptr<DocumentSSTableParser>> parsers;
		std::vector<bool> parser_is_first_visit;
		// 这些lca都是不包含null值的（也就是和null mask已经做了PDEP操作）
		DiskLcaResult(
			std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids,
			std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids,
			std::vector<std::shared_ptr<DocumentSSTableParser>> parsers)
			: doc_ids(std::move(doc_ids)), parser_ids(std::move(parser_ids)), parsers(std::move(parsers)) {
				parser_is_first_visit.resize(this->parsers.size(), true);
				bitmap_lca.resize(this->parsers.size());
				bitmap_lca_to_root.resize(this->parsers.size());
				bitmap_lca_null_mask.resize(this->parsers.size());	
			}
	};
	struct DiskXYResult {
		std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids;
		std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids;
		std::vector<std::shared_ptr<DocumentSSTableParser>> parsers;
		std::vector<std::vector<uint64_t>> bitmap_xy; // 每个parser的xy的bitmap
		DiskXYResult(
			std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids,
			std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids,
			std::vector<std::shared_ptr<DocumentSSTableParser>> parsers)
			: doc_ids(std::move(doc_ids)), parser_ids(std::move(parser_ids)), parsers(std::move(parsers)) {
				bitmap_xy.resize(this->parsers.size());
			}
	};

	

	// 在内存的x->lca->y过滤过程中的符合当前已筛选条件的所有lca节点信息
	struct MemoryLcaNodeInfo {
		std::vector<std::pair<doc_id_t, idx_t>> doc_ids[2]; // (doc_id, pool_index)，存的是内存中所有的doc_id及其在内存中的pool_index，doc_ids[0]存的是当前活跃的shard[0]，doc_ids[1]存的是当前不活跃的shard[1]
		std::vector<std::pair<uint16_t, bool>> lca_index_in_json_field_pool; // 内存中的lca节点在json解析成的树结构中的节点id及其过滤结果
		std::vector<size_t> lca_index_ranges[2]; // 跟doc_ids一一对应，存储属于每个doc_id的lca_index在lca_index_in_json_field_pool中的索引范围
		// [lca_index_ranges[i - 1], lca_index_ranges[i])范围内的lca_index属于doc_ids[i]中的doc_id
	};
	// 在内存的x->lca->y过滤过程中的符合当前已筛选条件的所有x或者y节点信息
	struct MemoryXYNodeInfo {
		std::vector<std::pair<doc_id_t, idx_t>> doc_ids[2]; // (doc_id, pool_index)，存的是内存中所有的doc_id及其在内存中的pool_index，doc_ids[0]存的是当前活跃的shard[0]，doc_ids[1]存的是当前不活跃的shard[1]
		std::vector<uint16_t> xy_index_in_json_field_pool;
		std::vector<size_t> xy_index_ranges[2]; // 跟doc_ids一一对应，存储属于每个doc_id的xy_index在xy_index_in_json_field_pool中的索引范围
		// [xy_index_ranges[i - 1], xy_index_ranges[i])范围内的xy_index属于doc_ids[i]中的doc_id
	}; 

	struct QueryBenchmarkTimings {
		uint64_t prepare_ns = 0;
		uint64_t x_to_lca_ns = 0;
		uint64_t sync_ns = 0;
		uint64_t lca_to_y_ns = 0;
		uint64_t sum_ns = 0;
	};

	class Transaction
	{
	public:
		Transaction() = delete;
		Transaction& operator=(const Transaction&) = delete;
		Transaction(const Transaction& txn) = delete;
		Transaction(time_t _write_epoch, time_t _read_epoch,
			DB* db, Version* _version, time_t pos = -1);
		Transaction(Transaction&& txn);
		~Transaction();

		doc_id_t AddDocument(collection_id_t collection_id, document_t document);
		void UpdateDocument(collection_id_t collection_id, document_t document, int update_type);
		void DeleteDocument(collection_id_t collection_id, doc_id_t doc_id);
		std::shared_ptr<DocumentEntry> GetDocument(Collection* collection, doc_id_t doc_id, time_t timestamp = 0);
		size_t GetDocumentCount(collection_id_t collection_id);
		uint64_t DebugSumInt64FieldByFilter(collection_id_t collection_id,
			field_type_t field_id_x,
			const ValueFilter<int64_t>& filter_x,
			field_type_t field_id_y,
			uint64_t mod);
		std::pair<uint64_t, QueryBenchmarkTimings> DebugBenchmarkInt64FieldByFilter(collection_id_t collection_id,
			field_type_t field_id_x,
			const ValueFilter<int64_t>& filter_x,
			field_type_t field_id_y,
			uint64_t mod);

		// 查询接口：执行多级过滤查询
		// query_conditions: 查询条件列表，每个条件包含field_id和filter
		// 返回: 满足所有查询条件的doc_id列表
		template<typename T>
		std::vector<doc_id_t> QueryDocuments(collection_id_t collection_id,
			const std::vector<QueryCondition<T>>& query_conditions);

	private:
		time_t write_epoch;
		time_t read_epoch;
		time_t time_pos;
		DB* db;
		Version* version;
		bool valid = true;

		template<typename T>
		std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> filter_from_x_to_y(Collection* collection, field_type_t field_id_x, field_type_t field_id_y,
			const ValueFilter<T>& filter_x, std::vector<DiskXYResult>& disk_x_results, MemoryXYNodeInfo& memory_xy_node_info, time_t read_epoch,
			QueryBenchmarkTimings* timings = nullptr);

		void sync_multi_layer_doc_ids(Collection* collection, field_type_t lca_field_id, MemoryLcaNodeInfo& memory_lca_node_info,
			std::vector<DiskLcaResult>& disk_results, time_t read_epoch);

		template<typename T>
		std::shared_ptr<MemoryLcaNodeInfo> get_memory_lca_node_info_from_memory_xy_node_info(Collection* collection, MemoryXYNodeInfo& memory_xy_node_info, field_type_t field_id_xy, field_type_t field_id_lca, const ValueFilter<T>& value_filter, time_t time);

		std::shared_ptr<MemoryXYNodeInfo> get_memory_xy_node_info_from_memory_lca_node_info(Collection* collection, MemoryLcaNodeInfo& memory_lca_node_info, field_type_t field_id_xy, field_type_t field_id_lca);

		template<typename T>
		T string_to_value(const std::string& str);


	};
}
