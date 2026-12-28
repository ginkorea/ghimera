#include "reader_layout.hpp"

#include <sqlite3.h>
#include <iterator>
#include <map>

#include "compat/layout.hpp"
#include "private_store.hpp"

namespace ghn::reader_layout {
namespace {
namespace old = compat::layout;

struct Table {
    const char* name;
    const char* prior;
    const char* columns;
    const char* index;
    const char* suffix = "_due";
};

constexpr Table bindings[] = {
    {"native_post_leads", old::leads,
     "(id INTEGER PRIMARY KEY, scope TEXT NOT NULL, key TEXT NOT NULL, payload TEXT NOT NULL,"
     " attempts INTEGER NOT NULL DEFAULT 0, UNIQUE(scope,key))",
     "(scope,attempts,id)", "_pending"},
    {"native_post_owners", old::owners,
     "(scope TEXT NOT NULL, owner TEXT NOT NULL, due REAL NOT NULL DEFAULT 0,"
     " hits INTEGER NOT NULL DEFAULT 1, seed INTEGER NOT NULL, active INTEGER NOT NULL DEFAULT 1,"
     " PRIMARY KEY(scope,owner))",
     "(scope,due) WHERE active=1"},
    {"native_post_threads", old::threads,
     "(scope TEXT NOT NULL, article TEXT NOT NULL, due REAL NOT NULL, payload TEXT NOT NULL,"
     " PRIMARY KEY(scope,article))",
     "(scope,due,article) WHERE due>=0"},
    {"native_video_visits", old::visits,
     "(scope TEXT NOT NULL, video TEXT NOT NULL, due REAL NOT NULL, payload TEXT NOT NULL,"
     " PRIMARY KEY(scope,video))",
     "(scope,due,video) WHERE due>=0"},
    {"native_channel_videos", old::videos,
     "(scope TEXT NOT NULL, video TEXT NOT NULL, signature TEXT NOT NULL, due REAL NOT NULL,"
     " enriched INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(scope,video))",
     "(scope,due,video) WHERE due>=0"},
};

std::string alias(const Table& table) {
    return std::string("CREATE VIEW ") + table.prior + " AS SELECT * FROM " + table.name;
}

void require_transaction(sqlite3* db) {
    if (sqlite3_get_autocommit(db)) throw DatabaseError("reader migration needs a transaction");
}
}  // namespace

const std::string& article_range() {
    static const auto range = std::string("item_key>='") + old::first + "' AND item_key<'" + old::past + "'";
    return range;
}

Layout inspect(sqlite3* db) {
    static const auto statement = [] {
        std::string query = "SELECT name,type,sql FROM main.sqlite_schema WHERE name IN (";
        for (const auto& table : bindings) {
            query += std::string("'") + table.name + "','" + table.prior + "',";
        }
        query.back() = ')';
        return query;
    }();
    Sql rows(db, statement);
    std::map<std::string, std::string> schema;
    while (rows.step())
        schema.emplace(rows.bytes(0), rows.bytes(1) == "table" ? "table" : rows.bytes(2));

    Layout layout{false, {}};
    for (const auto& table : bindings) {
        const auto current = schema.find(table.name);
        const auto prior = schema.find(table.prior);
        if (current != schema.end()) {
            if (current->second != "table" || prior == schema.end() || prior->second != alias(table))
                throw DatabaseError("conflicting reader tables or invalid compatibility view");
            layout.current = true;
            layout.tables.emplace_back(table.name);
        } else if (prior != schema.end()) {
            if (prior->second != "table") throw DatabaseError("invalid predecessor reader table");
            layout.tables.emplace_back(table.prior);
        } else
            layout.tables.emplace_back();
    }
    if (layout.current && schema.size() != 2 * std::size(bindings))
        throw DatabaseError("incomplete reader migration, restore a verified copy");
    return layout;
}

void install(sqlite3* db, bool read_only) {
    if (!read_only) require_transaction(db);
    const auto layout = inspect(db);
    if (layout.current) return;
    for (size_t i = 0; i < std::size(bindings); ++i) {
        const auto& table = bindings[i];
        const std::string name = table.name, prior = table.prior;
        const bool exists = !layout.tables[i].empty();
        if (read_only) {
            if (exists) Sql(db, "CREATE TEMP VIEW " + name + " AS SELECT * FROM main." + prior).run();
            continue;
        }
        if (exists)
            Sql(db, "ALTER TABLE " + prior + " RENAME TO " + name).run();
        else
            Sql(db, "CREATE TABLE " + name + table.columns).run();

        // SQLite moves the old index with the table. Keep its identifier so
        // neither upgrade nor rollback has to rebuild a populated index.
        const auto index = prior + table.suffix;
        Sql(db, "CREATE INDEX IF NOT EXISTS " + index + " ON " + name + table.index).run();
        // Old exports can still read the queue. An old writer cannot create an
        // empty second queue or build its indexes on a view.
        Sql(db, alias(table)).run();
    }
    if (!read_only) {
        Sql(db, std::string("CREATE INDEX IF NOT EXISTS ") + old::recency +
                    " ON items(watch_id,first_seen,item_key) WHERE " + article_range())
            .run();
    }
}

void rollback(sqlite3* db) {
    require_transaction(db);
    if (!inspect(db).current) throw DatabaseError("expected the current reader schema");
    for (const auto& table : bindings) {
        Sql(db, std::string("DROP VIEW ") + table.prior).run();
        Sql(db, std::string("ALTER TABLE ") + table.name + " RENAME TO " + table.prior).run();
    }
}
}  // namespace ghn::reader_layout
