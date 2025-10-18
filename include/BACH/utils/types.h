#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <math.h>

namespace BACH
{
	// 文档数据库类型定义
	using doc_id_t = uint64_t;           // 文档ID
	using collection_id_t = uint16_t;    // 集合ID
	using document_t = std::string;      // 文档内容(JSON字符串)
	using shard_id_t = uint32_t;         // 分片ID

	// 主键值类型（复合主键使用|分隔的字符串形式）
	using PrimaryKeyValue = std::string;

	using label_t = uint16_t;
	using vertex_t = uint32_t;
	using vertex_num_t = uint32_t;
	using vertex_pair_t = uint64_t;
	using edge_t = uint32_t;
	using edge_num_t = uint32_t;
	using edge_len_t = uint32_t;
	using vertex_edge_pair_t = uint64_t;
	using edge_property_t = double_t;
	using idx_t = uint32_t;
	using time_t = uint64_t;
	using filter_t = uint64_t;

	// 文档数据库字段类型定义
	enum class FieldType : uint8_t {
		STRING,
		INT64,
		INT32,
		DOUBLE,
		BOOL,
		ARRAY,
		GROUP,
		GROUPARRAY,
		NIL,  // 使用NIL替代NULL，避免与C++关键字冲突
		TIMESTAMP,
		BINARY,
	};
	const unsigned long singel_filter_allocation_size = sizeof(size_t) + sizeof(idx_t);
	const unsigned long singel_edge_total_info_size = sizeof(vertex_t) + sizeof(edge_property_t);
	const idx_t NONEINDEX = UINT32_MAX;
	const vertex_t MAXVERTEX = UINT32_MAX;
	const doc_id_t MAXDOCID = UINT64_MAX;
	const time_t MAXTIME = UINT64_MAX;
	const edge_property_t TOMBSTONE = std::numeric_limits<double>::max();
	const edge_property_t NOTFOUND = std::numeric_limits<double>::signaling_NaN();


	// 文档数据库比较器类型
	struct DocumentIdComparator {
		bool operator()(const std::pair<doc_id_t, idx_t>& a,
			const std::pair<doc_id_t, idx_t>& b) const {
			return a.first < b.first;
		}
	};

	struct FieldValueComparator {
		bool operator()(const std::pair<std::string, std::string>& a,
			const std::pair<std::string, std::string>& b) const {
			return a.first < b.first;
		}
	};
}