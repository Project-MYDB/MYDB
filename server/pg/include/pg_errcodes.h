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

#endif /* MYDB_PG_ERRCODES_H */
