/*
  Copyright (c) 2018, 2026, Oracle and/or its affiliates.
  Copyright (c) 2026, MariaDB plc.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL and, with respect to its
  modifications and additions, MariaDB plc hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#ifndef MYSQLROUTER_HTTP_STATIC_FILES_INCLUDED
#define MYSQLROUTER_HTTP_STATIC_FILES_INCLUDED

#include <string>

#include "http/base/request.h"
#include "mysqlrouter/component/http_server_component.h"

class HttpStaticFolderHandler : public ::http::base::RequestHandler {
 public:
  explicit HttpStaticFolderHandler(std::string static_basedir,
                                   std::string require_realm);

  void handle_request(http::base::Request &req) override { handle(req, false); }
  // Quick: a small file and every answer without one. Not quick: a realm,
  // which computes a password hash, and a file that takes long to read.
  bool handle_if_quick(http::base::Request &req) override {
    return handle(req, true);
  }

 private:
  /**
   * @param only_if_quick  leave the request alone if it can take long
   * @retval false the request was left alone
   */
  bool handle(http::base::Request &req, bool only_if_quick);

  std::string static_basedir_;
  std::string require_realm_;
};

#endif
