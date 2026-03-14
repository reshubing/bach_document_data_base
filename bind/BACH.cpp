#include "BACH.h"
#include "BACH/BACH.h"

namespace bach
{
	DB::DB(std::shared_ptr<BACH::Options> _options) :
		db(std::make_unique<BACH::DB>(_options)) {}
	DB::~DB() = default;
	Transaction DB::BeginTransaction()
	{
		return std::make_unique<BACH::Transaction>(db->BeginTransaction());
	}
	Transaction DB::BeginReadOnlyTransaction()
	{
		return std::make_unique<BACH::Transaction>(db->BeginReadOnlyTransaction());
	}
}