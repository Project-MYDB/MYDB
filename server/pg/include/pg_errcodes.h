/*
 * pg_errcodes.h — the SQLSTATE codes MyDB's pgwire layer sends.
 *
 * Values taken from PostgreSQL src/backend/utils/errcodes.txt.
 * Portions Copyright (c) 2003-2024, PostgreSQL Global Development Group
 * See THIRD_PARTY_NOTICES.md for the PostgreSQL License.
 *
 * Add codes here as the layer starts using them.
 */
#ifndef MYDB_PG_ERRCODES_H
#define MYDB_PG_ERRCODES_H

#define SQLSTATE_FEATURE_NOT_SUPPORTED              "0A000"
#define SQLSTATE_PROTOCOL_VIOLATION                 "08P01"
#define SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION "28000"
#define SQLSTATE_INVALID_PARAMETER_VALUE            "22023"
#define SQLSTATE_INVALID_PASSWORD                   "28P01"
#define SQLSTATE_INVALID_CATALOG_NAME               "3D000"
#define SQLSTATE_TOO_MANY_CONNECTIONS               "53300"
#define SQLSTATE_QUERY_CANCELED                     "57014"
#define SQLSTATE_PROGRAM_LIMIT_EXCEEDED             "54000"
#define SQLSTATE_INTERNAL_ERROR                     "XX000"

#endif /* MYDB_PG_ERRCODES_H */
