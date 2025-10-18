#pragma once

#include <vector>
#include "FileMetaData.h"
#include "BACH/memory/VertexEntry.h"

namespace BACH
{
	struct Compaction
	{
		label_t label_id;
		std::vector<FileMetaData*> file_list;
		idx_t target_level;
		doc_id_t doc_id_b;
		doc_id_t doc_id_e;
		doc_id_t doc_count;
		idx_t file_id;
		std::shared_ptr < DocumentShard > Persistence;
	};
}