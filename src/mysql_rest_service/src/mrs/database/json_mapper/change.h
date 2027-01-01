/*
 * Copyright (c) 2023, 2026, Oracle and/or its affiliates.
 * Copyright (c) 2026, 2027, MariaDB plc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2.0,
 * as published by the Free Software Foundation.
 *
 * This program is designed to work with certain software (including
 * but not limited to OpenSSL) that is licensed under separate terms,
 * as designated in a particular file or component or in included license
 * documentation.  The authors of MySQL and, with respect to its
 * modifications and additions, MariaDB plc hereby grant you an additional
 * permission to link the program and your derivative works with the
 * separately licensed software that they have either included with
 * the program or referenced in the documentation.
 *
 * This program is distributed in the hope that it will be useful,  but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 * the GNU General Public License, version 2.0, for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_CHANGE_H_
#define ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_CHANGE_H_

#include "mrs/database/query_rest_table_updater.h"

#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "helper/json/rapid_json_to_text.h"
#include "helper/json/to_sqlstring.h"
#include "mrs/database/json_mapper/common.h"
#include "mrs/database/json_mapper/errors.h"
#include "mrs/database/json_mapper/json_input.h"
#include "mrs/database/json_mapper/select.h"
#include "mrs/interface/rest_error.h"
#include "mysqld_error.h"

namespace mrs {
namespace database {
namespace dv {

class RowInsert;

// restd: what the operations of one document share
struct DocumentChanges {
  MySQLSession *session = nullptr;
  std::shared_ptr<Table> root;
  const rapidjson::Value *document = nullptr;  // as sent by the client
  const rapidjson::Value *current_document = nullptr;  // none for a new one

  // To run before everything else: new rows that nested objects reference,
  // and rows that change their parent (before the old parent, and the rows
  // that reference it, may be deleted).
  std::vector<std::shared_ptr<JsonMappingUpdater::Operation>> first;

  // Rows read from the database, which the operations compare with, by table
  // and key, and by the list that is to get them; null: there is none
  std::map<std::pair<std::string, const ForeignKeyReference *>,
           rapidjson::Document>
      current_rows;

  // New rows of nested objects by table and key: several may reference one
  std::map<std::string, const rapidjson::Value *> new_rows;

  // Changed columns by table and key: a row may be in a document twice
  std::map<std::string, std::map<std::string, std::string>> changed_rows;

  void note_change(const Table &table, const PrimaryKeyColumnValues &pk,
                   const std::string &column, const std::string &value);

  // Where the document has a row that is missing from a list: one that is in
  // another list was moved, and one that is in a list with another foreign key
  // is still needed.
  enum class Listed { kNowhere, kSameForeignKey, kOtherForeignKey };
  Listed find_in_lists(const ForeignKeyReference &fk,
                       const PrimaryKeyColumnValues &pk);

 private:
  struct ListedRow {
    PrimaryKeyColumnValues pk;
    std::set<std::string> foreign_keys;
  };
  // by table and by key
  using ListedRows = std::map<std::string, std::map<std::string, ListedRow>>;
  std::optional<ListedRows> listed_rows_;
  ListedRows current_listed_rows_;

  static void collect_listed_rows(const Table &table,
                                  const rapidjson::Value &row,
                                  const PrimaryKeyColumnValues &pk,
                                  ListedRows *rows);
};

// merge with RowChange and rename to RowChange
class JsonMappingUpdater::Operation
    : public Query,
      public std::enable_shared_from_this<JsonMappingUpdater::Operation> {
 protected:
  size_t affected_ = 0;

 public:
  std::weak_ptr<Operation> parent_;
  std::shared_ptr<Table> table_;
  const ObjectRowOwnership &row_ownership_;
  // owned by JsonMappingUpdater::apply(); none for a delete
  DocumentChanges *changes_;

 public:
  Operation(std::shared_ptr<Operation> parent, std::shared_ptr<Table> table,
            const ObjectRowOwnership &row_ownership)
      : parent_(parent),
        table_(table),
        row_ownership_(row_ownership),
        changes_(parent ? parent->changes_ : nullptr) {}

  Operation(std::shared_ptr<Operation> parent, std::shared_ptr<Table> table,
            const PrimaryKeyColumnValues &pk,
            const ObjectRowOwnership &row_ownership)
      : parent_(parent),
        table_(table),
        row_ownership_(row_ownership),
        changes_(parent ? parent->changes_ : nullptr),
        pk_(pk) {}

  void set_changes(DocumentChanges *changes) { changes_ = changes; }

  virtual const PrimaryKeyColumnValues &primary_key() const { return pk_; }

  virtual void run(MySQLSession *session) = 0;

  const std::shared_ptr<Table> &table() const { return table_; }

  std::shared_ptr<Operation> parent() const {
    if (!parent_.expired()) return parent_.lock();
    return {};
  }

  bool is_root() const { return parent_.expired() == true; }

  size_t affected() const { return affected_; }

  virtual void process(JSONInputObject input);

  virtual void on_parent_pk_resolved(
      const PrimaryKeyColumnValues & /* parent_pk */) {}

  virtual void append_match_condition(mysqlrouter::sqlstring &sql) const;

 protected:
  virtual void on_value(const Column & /* column */,
                        const JSONInputObject::MemberReference & /* value */) {}

  virtual void on_no_value(const Column & /* column */,
                           const JSONInputObject::MemberReference &) {}

  virtual void process_to_many(const ForeignKeyReference &ref,
                               JSONInputArray input) = 0;

  virtual void process_to_one(const ForeignKeyReference &ref,
                              JSONInputObject input) = 0;

 protected:
  bool add_row_owner_check(mysqlrouter::sqlstring *sql) const {
    if (row_ownership_.is_owned_table(*table_)) {
      sql->append_preformatted_sep(
          " ", row_ownership_.owner_check_expr(table_->table_alias));
      return true;
    }
    return false;
  }

  void execute(MySQLSession *session) override {
    Query::execute(session);
    affected_ = session->affected_rows();
  }

 protected:
  PrimaryKeyColumnValues pk_;
};

//

// restd: a condition for the rows of a nested list, or for the given ones of
// them, whose parents are the rows of the operation `parent`
mysqlrouter::sqlstring referencing_rows_condition(
    const JsonMappingUpdater::Operation &parent, const ForeignKeyReference &fk,
    const std::vector<PrimaryKeyColumnValues> &rows);

// restd: whether keys of the table that are equal for the server may be
// written in different ways ("abc" and "ABC")
bool has_ambiguous_key(const Table &table);

// restd: whether rows of the nested table may get another parent, or none
bool can_change_parent(const ForeignKeyReference &fk);

class RowChangeOperation : public JsonMappingUpdater::Operation {
 protected:
  RowChangeOperation(std::shared_ptr<Operation> parent,
                     std::shared_ptr<Table> table,
                     const ObjectRowOwnership &row_ownership)
      : Operation(parent, table, row_ownership) {}

  RowChangeOperation(std::shared_ptr<Operation> parent,
                     std::shared_ptr<Table> table,
                     const PrimaryKeyColumnValues &pk,
                     const ObjectRowOwnership &row_ownership)
      : Operation(parent, table, pk, row_ownership) {}

 public:
  void process_to_one(const ForeignKeyReference &ref,
                      JSONInputObject input) override;

 public:
  // Adds the changes to a row of the document that exists. `current` is the
  // row as it is in the database.
  void add_row_update(const std::shared_ptr<Table> &table,
                      const PrimaryKeyColumnValues &pk,
                      const rapidjson::Value &row,
                      const rapidjson::Value &current);

  // Adds a row of a nested list that the list does not have in the database:
  // a new one, or an existing one that gets this row as its parent.
  void add_listed_row(const ForeignKeyReference &fk,
                      const rapidjson::Value &row);

  // Deletes the rows that reference this one, or the given ones of them.
  void delete_rows_referencing_this(
      const ForeignKeyReference &fk,
      std::vector<PrimaryKeyColumnValues> rows = {});

  // The same, but keeps the rows and sets their foreign key to NULL.
  void unlink_rows_referencing_this(
      const ForeignKeyReference &fk,
      std::vector<PrimaryKeyColumnValues> rows = {});

  void on_value(const Column &column,
                const JSONInputObject::MemberReference &value) override;

  virtual void on_value(const Column &column,
                        const mysqlrouter::sqlstring &value);

  void on_no_value(const Column &column,
                   const JSONInputObject::MemberReference &) override;

  // FK reference from this table to the PK of another table
  void on_referenced_row(const ForeignKeyReference &fk,
                         const std::optional<PrimaryKeyColumnValues> &child_pk);

  // FK reference from another table to the PK of this
  void on_referencing_row(const ForeignKeyReference &fk,
                          std::shared_ptr<RowChangeOperation> ref_op);

  void set_column_sql_value(const Column &column,
                            const mysqlrouter::sqlstring &value);

  void set_column_value(const Column &column,
                        const mysqlrouter::sqlstring &value);

  void on_parent_pk_resolved(const PrimaryKeyColumnValues &parent_pk) override;

 protected:
  // Whether the row of this operation is in the database already
  virtual bool row_exists() const { return false; }

  // A list element must not name another parent than the row it is listed in,
  // unless it is as it was (`current`) before it got this parent.
  void check_link(const ForeignKeyReference &fk, const rapidjson::Value &row,
                  const rapidjson::Value *current) const;

  // Runs what this row needs first, and takes the generated keys of it.
  void run_before_operations(MySQLSession *session);

  // The row with the given key as a document, nullptr if there is none.
  // `new_link`: it is about to get this row as its parent.
  const rapidjson::Value *find_row(const std::shared_ptr<Table> &table,
                                   const PrimaryKeyColumnValues &pk,
                                   const ForeignKeyReference *new_link);

  // The key of the row `fk` references, from the values of this row's columns
  PrimaryKeyColumnValues referenced_key(const ForeignKeyReference &fk) const;

  // Inserts the row a nested object of this row stands for.
  void add_referenced_insert(const ForeignKeyReference &fk,
                             const rapidjson::Value &row,
                             const PrimaryKeyColumnValues &pk);

  void run_before(std::shared_ptr<Operation> op) { before_.push_back(op); }

  void run_after(std::shared_ptr<Operation> op) { after_.push_back(op); }

 protected:
  std::vector<mysqlrouter::sqlstring> columns_;
  std::vector<mysqlrouter::sqlstring> values_;
  std::vector<bool> not_updatable_;
  const ForeignKeyReference *pending_fk_to_parent_ = nullptr;
  // rows this one references whose keys are generated
  std::vector<
      std::pair<const ForeignKeyReference *, std::shared_ptr<Operation>>>
      pending_references_;

  std::list<std::shared_ptr<Operation>> before_;
  std::list<std::shared_ptr<Operation>> after_;
};

}  // namespace dv
}  // namespace database
}  // namespace mrs

#endif  // ROUTER_SRC_MYSQL_REST_SERVICE_SRC_MRS_DATABASE_JSON_MAPPER_VIEW_CHANGE_H_
