#include "BACH.h"
#include "BACH/BACH.h"

namespace bach
{
	DB::DB(std::shared_ptr<BACH::Options> _options) :
		db(std::make_unique<BACH::DB>(_options)) {}
	DB::~DB() = default;

	Transaction::Transaction(std::unique_ptr<BACH::Transaction> _txn) :
		txn(std::move(_txn)) {}
	Transaction::~Transaction() = default;

	doc_id_t Transaction::AddDocument(collection_id_t collection_id)
	{
		// Note: This wrapper is incomplete. The underlying BACH::Transaction::AddDocument
		// requires both collection_id and document. This is a simplified wrapper.
		throw std::runtime_error("bach::Transaction::AddDocument is not fully implemented. Use BACH::Transaction directly.");
	}

	Transaction DB::BeginTransaction()
	{
		return std::make_unique<BACH::Transaction>(db->BeginTransaction());
	}
	Transaction DB::BeginReadOnlyTransaction()
	{
		return std::make_unique<BACH::Transaction>(db->BeginReadOnlyTransaction());
	}
}