#include <string>
#include <memory>
#include <math.h>
#include <vector>
#include <functional>

#pragma once

namespace BACH
{
	using idx_t = uint32_t;
	using label_t = uint16_t;
#ifndef OPTION
#define OPTION
	struct Options
	{
		std::string STORAGE_DIR = "./output/db_storage";
		enum class MergingStrategy
		{
			LEVELING,
			TIERING,
			ELASTIC
		}
		MERGING_STRATEGY = MergingStrategy::ELASTIC;
		size_t MEM_TABLE_MAX_SIZE = 1 * 1024 * 1024;
		size_t LEVEL_0_MAX_SIZE = 512 * 1024 * 1024;
		size_t VERTEX_PROPERTY_MAX_SIZE = 512 * 1024 * 1024;
		vertex_t MEMORY_MERGE_NUM = 8192;
		vertex_t FILE_MERGE_NUM = 16;
		size_t READ_BUFFER_SIZE = 1024 * 1024;
		size_t WRITE_BUFFER_SIZE = 1024 * 1024;
		size_t NUM_OF_COMPACTION_THREAD = 8;
		size_t QUERY_LIST_SIZE = 160;
		size_t MAX_FILE_READER_CACHE_SIZE = 0;
		size_t MAX_WORKER_THREAD = 16;
		double FALSE_POSITIVE = 0.01;
		size_t MAX_LEVEL = 5;
		size_t LEVEL_SIZE_RITIO = 10;
	};
#else
	struct Options;
#endif
	class DB;
	class Transaction;
}

namespace bach
{
	using label_t = BACH::label_t;

	class Transaction;
	class DB
	{
	public:
		DB(std::shared_ptr<BACH::Options> _options);
		~DB();
		Transaction BeginTransaction();
		Transaction BeginReadOnlyTransaction();
		void AddCollection(std::string collection_name);
		void CompactAll(double_t ratio);
	private:
		const std::unique_ptr<BACH::DB> db;
	};
	class Transaction
	{
	public:
		Transaction(std::unique_ptr<BACH::Transaction> _txn);
		~Transaction();
		doc_id_t AddDocument(collection_id_t collection_id);
		void PutDocument(collection_id_t collection_id, doc_id_t doc_id, std::string_view property);
		// void PutVertex(label_t label, vertex_t vertex_id, std::string_view property);
		// std::shared_ptr<std::string> GetVertex(vertex_t vertex, label_t label);
		// void DelVertex(vertex_t vertex, label_t label);
		// vertex_t GetVertexNum(label_t label);

		// void PutEdge(vertex_t src, vertex_t dst, label_t label,
		// 	edge_property_t property, bool delete_old = false);
		// void DelEdge(vertex_t src, vertex_t dst, label_t label);
		// edge_property_t GetEdge(
		// 	vertex_t src, vertex_t dst, label_t label);
		// std::shared_ptr<std::vector<std::pair<vertex_t, edge_property_t>>>
		// 	GetEdges(vertex_t src, label_t label,
		// 		const std::function<bool(edge_property_t&)>& func = [](edge_property_t x) {return true; });
		// void EdgeLabelScan(label_t label,
		// 	const std::function<void(vertex_t&, vertex_t&, edge_property_t&)>& func);

	private:
		const std::unique_ptr<BACH::Transaction> txn;
	};
}