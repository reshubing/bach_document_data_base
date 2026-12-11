#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <sul/dynamic_bitset.hpp>
#include "BLEND/file/FileReader.h"
#include "BLEND/utils/types.h"
#include "BLEND/utils/utils.h"

namespace BLEND
{
	// Immutable query indexes associated with one SSTable. doc_ids are independent
	// of the query; LCA boundaries are keyed by lca_field_id because every LCA
	// has a different occurrence space and root mask.
	struct SstableLcaBoundaryIndex {
		size_t n_lca = 0;
		std::vector<uint32_t> doc_start;
		std::vector<uint32_t> doc_len;
	};
	// Read-only columnar metadata that is stable for the lifetime of an SSTable.
	// Keeping it beside the query index avoids asking every parser instance for
	// the same field layout during bitmap preparation.
	struct SstableFieldLayout {
		uint32_t value_count = 0;
		uint32_t include_null_count = 0;
		uint64_t data_len = 0;
		sstable_offset_t offset = 0;
	};
	// Complete immutable footer metadata used to initialize a transaction-local
	// parser without rereading the same SSTable footer on every query.
	struct SstableFileLayout {
		std::vector<SstableFieldLayout> fields;
		sstable_offset_t columnar_data_offset = 0;
		sstable_offset_t doc_msg_list_offset = 0;
		sstable_offset_t columnar_data_offset_list_offset = 0;
		size_t doc_count = 0;
	};
	struct SstableQueryIndex {
		std::vector<doc_id_t> doc_ids;
		bool doc_ids_ready = false;
		std::shared_ptr<const SstableFileLayout> file_layout;
		std::unordered_map<field_type_t,
			std::shared_ptr<const SstableLcaBoundaryIndex>> lca_boundaries;
		std::vector<std::shared_ptr<const SstableFieldLayout>> field_layouts;
		// Immutable bitmap metadata. Entries are populated lazily by parser
		// handles and are safe to share across transactions for the same file.
		std::vector<std::shared_ptr<const std::vector<uint64_t>>> null_masks;
		std::vector<std::vector<std::shared_ptr<const std::vector<uint64_t>>>> level_masks;
		std::vector<std::shared_ptr<const std::vector<uint64_t>>> to_root_masks;
		std::shared_ptr<const std::vector<uint64_t>> root_mask;
	};
	struct FileMetaData
	{
		std::string file_name;
		label_t label;
		collection_id_t collection_id;
		idx_t level;
		doc_id_t doc_id_b;
		doc_id_t doc_id_e;
		doc_id_t doc_count;
		idx_t file_id;
		std::atomic<idx_t> ref = 0;
		size_t file_size;
		bool deletion = false;
		bool merging = false;
		sul::dynamic_bitset<>* filter = NULL;
		std::atomic<FileReader*> reader = NULL;
		idx_t reader_pos = -1;
		size_t id = 0;
		// Query indexes are populated lazily. Multiple analytical threads can
		// reach the same SSTable at once, so both shared_ptr publication and the
		// mutable vector/map contents must be protected.
		mutable std::mutex query_index_mutex;
		std::shared_ptr<SstableQueryIndex> query_index;

		FileMetaData() = default;
		FileMetaData(FileMetaData&& x) :
			file_name(x.file_name), label(x.label), collection_id(x.collection_id), level(x.level),
			doc_id_b(x.doc_id_b), doc_id_e(x.doc_id_e), doc_count(x.doc_count),
			file_id(x.file_id), ref(x.ref.load()),
			file_size(x.file_size), deletion(x.deletion), merging(x.merging), filter(x.filter),
			reader(x.reader.load()), id(x.id), query_index(std::move(x.query_index)) {}
		FileMetaData(label_t label, idx_t level, doc_id_t doc_id_b, idx_t file_id, const std::string& label_name) :
			label(label), collection_id(label), level(level), doc_id_b(doc_id_b), doc_id_e(0), doc_count(0),
			file_id(file_id), id((size_t)label << 56 | (size_t)level << 48 | (size_t)doc_id_b << 16 | (size_t)file_id)
		{
			file_name = util::BuildSSTPath(label_name, level, doc_id_b, file_id);
		}
	};
}
