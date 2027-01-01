-- Copyright (c) 2027, MariaDB plc.
--
-- This program is free software; you can redistribute it and/or modify
-- it under the terms of the GNU General Public License as published by
-- the Free Software Foundation; version 2 of the License.
--
-- This program is distributed in the hope that it will be useful,
-- but WITHOUT ANY WARRANTY; without even the implied warranty of
-- MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
-- GNU General Public License for more details.
--
-- You should have received a copy of the GNU General Public License
-- along with this program; if not, write to the Free Software
-- Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

-- For own_writes.py (restd.sh own-writes-setup): the table of the service of
-- restd.sh once more, at /svc/app/notec, with a response cache of 30 s and
-- behind a sign-in with a database account (MariaDB Internal). A read waits
-- up to 3 s for a GTID on its replica before it runs on the primary.
USE mariadb_rest_service;

DELETE f FROM data_mapping_field f
  JOIN data_mapping m ON f.data_mapping_id = m.id
  JOIN rest_object o ON m.rest_object_id = o.id WHERE o.request_path = '/notec';
DELETE m FROM data_mapping m
  JOIN rest_object o ON m.rest_object_id = o.id WHERE o.request_path = '/notec';
DELETE FROM rest_object WHERE request_path = '/notec';
DELETE u FROM mrs_user u
  JOIN auth_app a ON u.auth_app_id = a.id WHERE a.name = 'own writes';
DELETE h FROM service_has_auth_app h
  JOIN auth_app a ON h.auth_app_id = a.id WHERE a.name = 'own writes';
DELETE FROM auth_app WHERE name = 'own writes';

SET @schema_id = (SELECT id FROM rest_schema WHERE request_path = '/app' LIMIT 1);

SET @object_id = get_sequence_id();
INSERT INTO rest_object
  (id, object_type, rest_schema_id, name, request_path, requires_auth,
   crud_operations, format, options)
  VALUES (@object_id, 'TABLE', @schema_id, 'note', '/notec', 1,
          'CREATE,READ,UPDATE,DELETE', 'FEED',
          '{"result": {"cacheTimeToLive": 30}, "sqlQuery": {"wait": 3}}');

SET @mapping_id = get_sequence_id();
INSERT INTO data_mapping (id, rest_object_id, name, options)
  VALUES (@mapping_id, @object_id, 'notec',
          '{"dataMappingViewInsert": true, "dataMappingViewUpdate": true,
            "dataMappingViewDelete": true}');

INSERT INTO data_mapping_field
  (id, name, data_mapping_id, enabled, position, db_column)
  SELECT get_sequence_id(), COLUMN_NAME, @mapping_id, 1, ORDINAL_POSITION,
         JSON_OBJECT('name', COLUMN_NAME, 'datatype', COLUMN_TYPE,
                     'auto_inc', EXTRA LIKE '%auto_increment%',
                     'not_null', IS_NULLABLE <> 'YES',
                     'is_primary', COLUMN_KEY LIKE '%PRI%',
                     'id_generation',
                     IF(EXTRA = 'auto_increment', 'auto_inc', NULL),
                     'srid', NULL)
    FROM information_schema.COLUMNS
   WHERE TABLE_SCHEMA = 'failover_test' AND TABLE_NAME = 'note';

SET @auth_app_id = get_sequence_id();
INSERT INTO auth_app
  (id, auth_vendor_id, name, enabled, limit_to_registered_users,
   default_role_id)
  VALUES (@auth_app_id,
          (SELECT id FROM auth_vendor WHERE name = 'MariaDB Internal'),
          'own writes', 1, 0,
          (SELECT id FROM mrs_role WHERE caption = 'Full Access'));
INSERT INTO service_has_auth_app (service_id, auth_app_id)
  SELECT id, @auth_app_id FROM service WHERE url_context_root = '/svc';

-- The account own_writes.py signs in with, registered here: a first sign-in
-- registers its user through the read connection, which a replica refuses.
SET @user_id = get_sequence_id();
INSERT INTO mrs_user (id, auth_app_id, name, vendor_user_id, login_permitted)
  VALUES (@user_id, @auth_app_id, 'own_writes', 'own_writes@%', 1);
INSERT INTO mrs_user_has_role (user_id, role_id)
  SELECT @user_id, id FROM mrs_role WHERE caption = 'Full Access';
