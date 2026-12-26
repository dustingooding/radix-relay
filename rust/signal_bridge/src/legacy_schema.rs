//! Migration of databases created before radix-relay used lotl (0.4.x and earlier)
//!
//! Those versions stored contacts under different column names and required a Nostr public key
//! that anyone could compute from the contact's identity. Contacts and message history are kept.
//! The old Nostr keys are dropped, so each contact becomes reachable again once they publish a
//! bundle that proves their new key.

use lotl::db_connection::DbConnection;
use lotl::error::Result;
use rusqlite::Connection;
use std::path::Path;

/// Converts a database to the lotl schema if an older version created it
pub fn migrate(db_path: &str) -> Result<()> {
    if !Path::new(db_path).exists() {
        return Ok(());
    }

    let database = DbConnection::new(db_path)?;
    let connection = database.connection();
    let mut connection = connection.lock().unwrap();
    if has_column(&connection, "contacts", "rdx_fingerprint")? {
        convert_to_lotl_schema(&mut connection)?;
    }
    Ok(())
}

fn has_column(connection: &Connection, table: &str, column: &str) -> Result<bool> {
    Ok(connection.query_row(
        "SELECT EXISTS (SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2)",
        [table, column],
        |row| row.get(0),
    )?)
}

fn convert_to_lotl_schema(connection: &mut Connection) -> Result<()> {
    // Replacing the contacts table would otherwise cascade and delete all message history
    connection.pragma_update(None, "foreign_keys", false)?;

    let transaction = connection.transaction()?;
    if has_column(&transaction, "conversations", "rdx_fingerprint")? {
        transaction.execute_batch(
            "ALTER TABLE conversations RENAME COLUMN rdx_fingerprint TO fingerprint;",
        )?;
    }
    transaction.execute_batch(
        "ALTER TABLE contacts RENAME COLUMN rdx_fingerprint TO fingerprint;
         CREATE TABLE migrated_contacts (
             fingerprint TEXT PRIMARY KEY,
             signal_identity_key BLOB NOT NULL,
             user_alias TEXT,
             first_seen INTEGER NOT NULL,
             last_updated INTEGER NOT NULL
         );
         INSERT INTO migrated_contacts
             SELECT fingerprint, signal_identity_key, user_alias, first_seen, last_updated
             FROM contacts;
         DROP TABLE contacts;
         ALTER TABLE migrated_contacts RENAME TO contacts;",
    )?;
    transaction.commit()?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::SignalBridge;
    use lotl::message_history::get_conversation_messages;

    const LEGACY_SCHEMA: &str = "
        CREATE TABLE schema_info (
            version INTEGER NOT NULL DEFAULT 1,
            updated_at INTEGER DEFAULT (strftime('%s', 'now'))
        );
        INSERT INTO schema_info (version) VALUES (2);
        CREATE TABLE contacts (
            rdx_fingerprint TEXT PRIMARY KEY,
            nostr_pubkey TEXT UNIQUE NOT NULL,
            user_alias TEXT,
            signal_identity_key BLOB NOT NULL,
            first_seen INTEGER NOT NULL,
            last_updated INTEGER NOT NULL
        );
        CREATE INDEX idx_contacts_alias ON contacts(user_alias) WHERE user_alias IS NOT NULL;
        CREATE TABLE conversations (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            rdx_fingerprint TEXT NOT NULL UNIQUE,
            nostr_pubkey TEXT,
            last_message_timestamp INTEGER NOT NULL,
            unread_count INTEGER DEFAULT 0,
            archived BOOLEAN DEFAULT 0,
            FOREIGN KEY (rdx_fingerprint) REFERENCES contacts(rdx_fingerprint) ON DELETE CASCADE
        );
        CREATE TABLE messages (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            conversation_id INTEGER NOT NULL,
            direction INTEGER NOT NULL,
            timestamp INTEGER NOT NULL,
            message_type INTEGER NOT NULL,
            content BLOB NOT NULL,
            delivery_status INTEGER DEFAULT 0,
            was_prekey_message BOOLEAN DEFAULT 0,
            session_established BOOLEAN DEFAULT 0,
            FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE
        );
        INSERT INTO contacts VALUES ('RDX:alice', 'guessable', 'alice', x'05', 1, 2);
        INSERT INTO conversations (id, rdx_fingerprint, last_message_timestamp)
            VALUES (1, 'RDX:alice', 3);
        INSERT INTO messages (conversation_id, direction, timestamp, message_type, content)
            VALUES (1, 0, 3, 0, x'68656c6c6f');";

    fn legacy_database(name: &str) -> String {
        let path = std::env::temp_dir()
            .join(format!("{}_{:016x}.db", name, rand::random::<u64>()))
            .to_str()
            .unwrap()
            .to_string();
        let database = DbConnection::new(&path).unwrap();
        let connection = database.connection();
        connection
            .lock()
            .unwrap()
            .execute_batch(LEGACY_SCHEMA)
            .unwrap();
        path
    }

    fn remove_database(path: &str) {
        let _ = std::fs::remove_file(path);
        let _ = std::fs::remove_file(format!("{}.key", path));
    }

    #[tokio::test]
    async fn legacy_contacts_and_history_survive() {
        let path = legacy_database("legacy_history");

        let bridge = SignalBridge::new(&path).await.unwrap();

        let contact = bridge.lookup_contact("alice").unwrap();
        assert_eq!(contact.rdx_fingerprint, "RDX:alice");
        assert_eq!(contact.nostr_pubkey, "");
        let connection = bridge.lotl.connection();
        let messages =
            get_conversation_messages(&connection.lock().unwrap(), "RDX:alice", 10, 0).unwrap();
        assert_eq!(messages.len(), 1);
        assert_eq!(messages[0].plaintext, b"hello");
        remove_database(&path);
    }

    #[tokio::test]
    async fn migrated_database_accepts_new_peers_and_reopens() {
        let path = legacy_database("legacy_new_peer");
        let peer_path = format!("{}.peer", path);
        let mut peer = SignalBridge::new(&peer_path).await.unwrap();
        let bundle = peer.generate_pre_key_bundle().await.unwrap().bytes;

        let mut bridge = SignalBridge::new(&path).await.unwrap();
        let fingerprint = bridge
            .add_contact_and_establish_session(&bundle, Some("bob"))
            .await
            .unwrap();
        bridge.encrypt_message(&fingerprint, b"hi").await.unwrap();
        drop(bridge);

        let reopened = SignalBridge::new(&path).await.unwrap();
        assert_eq!(reopened.list_contacts().unwrap().len(), 2);
        remove_database(&path);
        remove_database(&peer_path);
    }
}
