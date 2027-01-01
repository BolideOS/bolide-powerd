/*
 * Copyright (C) 2026 BolideOS Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef OLDHEALTHSQL_H
#define OLDHEALTHSQL_H

// What earlier versions of healthstore.cpp do to health.db, copied from these
// commits unchanged. For tests of going back to one of them.
struct OldHealthSql {
    const char *commit;
    // Run on open.
    const char *schema[7];
    const char *insertSample;
    const char *saveWorkout;
    // noteUnsent(), if it has one.
    const char *note;
    // Deletes what is older than a number of days: from this minute, or whole
    // days.
    const char *prune;
    bool prunesWholeDays;
    const char *notePrune;
};

const OldHealthSql kOldHealthSql[] = {
    {"aba391c",
     {
      "CREATE TABLE IF NOT EXISTS health_samples ("
      "  ts INTEGER NOT NULL,"
      "  metric TEXT NOT NULL,"
      "  value REAL NOT NULL,"
      "  quality INTEGER DEFAULT 0,"
      "  source TEXT NOT NULL DEFAULT 'unknown',"
      "  source_ts INTEGER NOT NULL DEFAULT 0,"
      "  metadata TEXT"
      ")",
      "CREATE INDEX IF NOT EXISTS idx_metric_ts "
      "ON health_samples(metric, ts)",
      "CREATE TABLE IF NOT EXISTS workout_state ("
      "  session_id TEXT PRIMARY KEY,"
      "  active INTEGER NOT NULL,"
      "  paused INTEGER NOT NULL,"
      "  status TEXT NOT NULL,"
      "  workout_type TEXT NOT NULL,"
      "  profile_id TEXT NOT NULL,"
      "  previous_profile_id TEXT,"
      "  start_ts INTEGER NOT NULL,"
      "  last_heartbeat INTEGER NOT NULL,"
      "  updated_at INTEGER NOT NULL,"
      "  state_json TEXT NOT NULL"
      ")",
      "CREATE INDEX IF NOT EXISTS idx_workout_state_recovery "
      "ON workout_state(active, updated_at)",
      "CREATE TABLE IF NOT EXISTS sync_watermarks ("
      "  category TEXT PRIMARY KEY,"
      "  acked_ts INTEGER NOT NULL DEFAULT 0"
      ")"},
     "INSERT INTO health_samples "
     "(ts, metric, value, quality, source, source_ts, metadata, "
     "workout_session_id) "
     "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
     "INSERT INTO workout_state "
     "(session_id, active, paused, status, workout_type, profile_id, "
     "previous_profile_id, start_ts, last_heartbeat, updated_at, state_json) "
     "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
     "ON CONFLICT(session_id) DO UPDATE SET "
     "active=excluded.active, paused=excluded.paused, "
     "status=excluded.status, workout_type=excluded.workout_type, "
     "profile_id=excluded.profile_id, "
     "previous_profile_id=excluded.previous_profile_id, "
     "start_ts=excluded.start_ts, last_heartbeat=excluded.last_heartbeat, "
     "updated_at=excluded.updated_at, state_json=excluded.state_json",
     nullptr,
     "DELETE FROM health_samples WHERE ts < ?",
     false,
     nullptr},
    {"b281dc9",
     {
      "CREATE TABLE IF NOT EXISTS health_samples ("
      "  ts INTEGER NOT NULL,"
      "  metric TEXT NOT NULL,"
      "  value REAL NOT NULL,"
      "  quality INTEGER DEFAULT 0,"
      "  source TEXT NOT NULL DEFAULT 'unknown',"
      "  source_ts INTEGER NOT NULL DEFAULT 0,"
      "  metadata TEXT"
      ")",
      "CREATE INDEX IF NOT EXISTS idx_metric_ts "
      "ON health_samples(metric, ts)",
      "CREATE TABLE IF NOT EXISTS workout_state ("
      "  session_id TEXT PRIMARY KEY,"
      "  active INTEGER NOT NULL,"
      "  paused INTEGER NOT NULL,"
      "  status TEXT NOT NULL,"
      "  workout_type TEXT NOT NULL,"
      "  profile_id TEXT NOT NULL,"
      "  previous_profile_id TEXT,"
      "  start_ts INTEGER NOT NULL,"
      "  last_heartbeat INTEGER NOT NULL,"
      "  updated_at INTEGER NOT NULL,"
      "  state_json TEXT NOT NULL"
      ")",
      "CREATE INDEX IF NOT EXISTS idx_workout_state_recovery "
      "ON workout_state(active, updated_at)",
      "CREATE TABLE IF NOT EXISTS sync_watermarks ("
      "  category TEXT PRIMARY KEY,"
      "  acked_ts INTEGER NOT NULL DEFAULT 0"
      ")",
      "CREATE TABLE IF NOT EXISTS phone_unsent ("
      "  category TEXT PRIMARY KEY,"
      "  from_ms INTEGER NOT NULL DEFAULT 0,"
      "  revision INTEGER NOT NULL DEFAULT 0,"
      "  zone TEXT,"
      "  complete_from_ms INTEGER NOT NULL DEFAULT 0"
      ")",
      "INSERT OR IGNORE INTO phone_unsent (category) "
      "VALUES ('hr'), ('steps'), ('workout_sessions')"},
     "INSERT INTO health_samples "
     "(ts, metric, value, quality, source, source_ts, metadata, "
     "workout_session_id) "
     "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
     "INSERT INTO workout_state "
     "(session_id, active, paused, status, workout_type, profile_id, "
     "previous_profile_id, start_ts, last_heartbeat, updated_at, state_json) "
     "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
     "ON CONFLICT(session_id) DO UPDATE SET "
     "active=excluded.active, paused=excluded.paused, "
     "status=excluded.status, workout_type=excluded.workout_type, "
     "profile_id=excluded.profile_id, "
     "previous_profile_id=excluded.previous_profile_id, "
     "start_ts=excluded.start_ts, last_heartbeat=excluded.last_heartbeat, "
     "updated_at=excluded.updated_at, state_json=excluded.state_json",
     "UPDATE phone_unsent SET from_ms=MIN(from_ms,?), revision=revision+1 "
     "WHERE category=?",
     "DELETE FROM health_samples WHERE ts < ?",
     true,
     "UPDATE phone_unsent SET complete_from_ms=? "
     "WHERE category='steps'"},
};

#endif // OLDHEALTHSQL_H
