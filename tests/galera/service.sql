-- Copyright (c) 2026, MariaDB plc.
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

-- A REST service for the failover tests (restd.sh setup): the table
-- failover_test.note at /svc/app/note, without authentication.
CREATE SCHEMA IF NOT EXISTS failover_test;
CREATE OR REPLACE TABLE failover_test.note (
  id INT NOT NULL AUTO_INCREMENT PRIMARY KEY,
  client VARCHAR(32) NOT NULL,
  seq INT NOT NULL,
  UNIQUE KEY (client, seq)
);

UPDATE mariadb_rest_service.config SET service_enabled = 1;

-- the host every request matches, which the schema comes with
SET @host_id = (SELECT id FROM mariadb_rest_service.url_host WHERE name = '');

SET @service_id = mariadb_rest_service.get_sequence_id();
INSERT INTO mariadb_rest_service.service
  (id, url_host_id, url_context_root, url_protocol, published)
  VALUES (@service_id, @host_id, '/svc', 'HTTP', 1);

SET @schema_id = mariadb_rest_service.get_sequence_id();
INSERT INTO mariadb_rest_service.rest_schema
  (id, service_id, name, request_path, requires_auth)
  VALUES (@schema_id, @service_id, 'failover_test', '/app', 0);

SET @object_id = mariadb_rest_service.get_sequence_id();
INSERT INTO mariadb_rest_service.rest_object
  (id, object_type, rest_schema_id, name, request_path, requires_auth,
   crud_operations, format)
  VALUES (@object_id, 'TABLE', @schema_id, 'note', '/note', 0,
          'CREATE,READ,UPDATE,DELETE', 'FEED');

SET @mapping_id = mariadb_rest_service.get_sequence_id();
INSERT INTO mariadb_rest_service.data_mapping (id, rest_object_id, name, options)
  VALUES (@mapping_id, @object_id, 'note',
          '{"dataMappingViewInsert": true, "dataMappingViewUpdate": true,
            "dataMappingViewDelete": true}');

INSERT INTO mariadb_rest_service.data_mapping_field
  (id, name, data_mapping_id, enabled, position, db_column)
  SELECT mariadb_rest_service.get_sequence_id(), COLUMN_NAME, @mapping_id, 1,
         ORDINAL_POSITION,
         JSON_OBJECT('name', COLUMN_NAME, 'datatype', COLUMN_TYPE,
                     'auto_inc', EXTRA LIKE '%auto_increment%',
                     'not_null', IS_NULLABLE <> 'YES',
                     'is_primary', COLUMN_KEY LIKE '%PRI%',
                     'id_generation',
                     IF(EXTRA = 'auto_increment', 'auto_inc', NULL),
                     'srid', NULL)
    FROM information_schema.COLUMNS
   WHERE TABLE_SCHEMA = 'failover_test' AND TABLE_NAME = 'note';

GRANT SELECT, INSERT, UPDATE, DELETE ON failover_test.note
  TO mariadb_rest_service_data_provider;
