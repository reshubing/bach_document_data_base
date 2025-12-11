#pragma once

#include "DB.h"
#include "BACH/sstable/SSTableParser.h"

namespace BACH
{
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
		std::shared_ptr<DocumentEntry> GetDocument(Collection* collection, doc_id_t doc_id, time_t timestamp = read_epoch);
		size_t GetDocumentCount(collection_id_t collection_id);

	private:
		time_t write_epoch;
		time_t read_epoch;
		DB* db;
		Version* version;
		size_t time_pos;
		bool valid = true;
	};
}