//! Signal Protocol FFI bridge for Radix Relay
//!
//! Thin CXX wrapper around the lotl Signal Protocol library,
//! providing C++ interop for end-to-end encryption.

mod legacy_schema;

use base64::Engine;
use lotl::integrations::nostr::{
    NostrBundleInfo, NostrConfig, NostrUnwrapResult, NOSTR_TIMESTAMP_JITTER,
};
use lotl::message_history::{
    self, DeliveryStatus, ExtendedConversationRecord, MessageType, StoredMessage,
};
use lotl::storage_trait::{
    ExtendedIdentityStore, ExtendedKyberPreKeyStore, ExtendedPreKeyStore, ExtendedSessionStore,
    ExtendedSignedPreKeyStore, SignalStorageContainer,
};
use lotl::types::MessageDirection;
use lotl::{Config as LotlConfig, Lotl};
use nostr::{EventBuilder, Keys, Kind, Tag};
use std::time::{SystemTime, UNIX_EPOCH};

const RADIX_FINGERPRINT_SALT: &str = "radix-identity-fingerprint";
const RADIX_FINGERPRINT_PREFIX: &str = "RDX:";
const RADIX_NOSTR_DERIVATION_CONTEXT: &str = "radix_relay_nostr_derivation";
const GIFT_WRAP_KIND: u32 = 1059;

/// Main bridge between C++ and Rust Signal Protocol implementation.
/// Wraps the lotl library with Radix-specific configuration.
pub struct SignalBridge {
    lotl: Lotl,
    nostr_config: NostrConfig,
}

/// Message unwrapped from a Nostr event
#[derive(Debug)]
pub struct ReceivedMessage {
    pub sender_rdx: String,
    pub plaintext: Vec<u8>,
    /// When the sender sent it, in milliseconds since the Unix epoch
    pub timestamp: u64,
    pub should_republish_bundle: bool,
}

impl SignalBridge {
    pub async fn new(db_path: &str) -> Result<Self, SignalBridgeError> {
        if let Some(parent) = std::path::Path::new(db_path).parent() {
            std::fs::create_dir_all(parent)?;
        }

        let config = LotlConfig {
            db_path: db_path.to_string(),
            fingerprint_salt: RADIX_FINGERPRINT_SALT.to_string(),
            fingerprint_prefix: RADIX_FINGERPRINT_PREFIX.to_string(),
            ..Default::default()
        };

        legacy_schema::migrate(db_path)?;
        let lotl = Lotl::new(config).await?;

        // Create app-specific tables not managed by lotl
        {
            let conn = lotl.connection();
            let conn = conn.lock().unwrap();

            conn.execute(
                "CREATE TABLE IF NOT EXISTS settings (
                    key TEXT PRIMARY KEY,
                    value TEXT NOT NULL,
                    updated_at INTEGER DEFAULT (strftime('%s', 'now'))
                )",
                [],
            )
            .map_err(|e| SignalBridgeError::Storage(e.to_string()))?;

            conn.execute(
                "CREATE TABLE IF NOT EXISTS bundle_metadata (
                    id INTEGER PRIMARY KEY CHECK (id = 1),
                    pre_key_id INTEGER NOT NULL,
                    signed_pre_key_id INTEGER NOT NULL,
                    kyber_pre_key_id INTEGER NOT NULL,
                    published_at INTEGER NOT NULL
                )",
                [],
            )
            .map_err(|e| SignalBridgeError::Storage(e.to_string()))?;
        }

        let nostr_config = NostrConfig {
            derivation_context: RADIX_NOSTR_DERIVATION_CONTEXT.to_string(),
            bundle_tag: "radix_prekey_bundle_v1".to_string(),
        };

        Ok(Self { lotl, nostr_config })
    }

    fn messages_synced_at(&self) -> Result<u64, SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        let mut stmt = conn
            .prepare("SELECT value FROM settings WHERE key = 'last_message_timestamp'")
            .map_err(|e| SignalBridgeError::Storage(e.to_string()))?;

        match stmt.query_row([], |row| row.get::<_, String>(0)) {
            Ok(value_str) => value_str
                .parse::<u64>()
                .map_err(|e| SignalBridgeError::Storage(e.to_string())),
            Err(rusqlite::Error::QueryReturnedNoRows) => Ok(0),
            Err(e) => Err(SignalBridgeError::Storage(e.to_string())),
        }
    }

    /// Records when the relay had delivered every message stored for us
    fn record_messages_synced(&self, timestamp: u64) -> Result<(), SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        // The key keeps the name that earlier versions gave it
        conn.execute(
            "INSERT OR REPLACE INTO settings (key, value, updated_at) VALUES ('last_message_timestamp', ?1, strftime('%s', 'now'))",
            [timestamp.to_string()],
        ).map_err(|e| SignalBridgeError::Storage(e.to_string()))?;
        Ok(())
    }

    fn record_published_bundle(
        &self,
        pre_key_id: u32,
        signed_pre_key_id: u32,
        kyber_pre_key_id: u32,
    ) -> Result<(), SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_secs();

        conn.execute(
            "INSERT OR REPLACE INTO bundle_metadata (id, pre_key_id, signed_pre_key_id, kyber_pre_key_id, published_at)
             VALUES (1, ?1, ?2, ?3, ?4)",
            rusqlite::params![pre_key_id, signed_pre_key_id, kyber_pre_key_id, now],
        ).map_err(|e| SignalBridgeError::Storage(e.to_string()))?;
        Ok(())
    }

    /// Encrypts a message for a peer and wraps it in a Nostr event that hides who sent it
    ///
    /// Returns the event as JSON, ready to publish.
    pub async fn wrap_message(
        &mut self,
        peer: &str,
        plaintext: &[u8],
    ) -> Result<String, SignalBridgeError> {
        if peer.is_empty() {
            return Err(SignalBridgeError::InvalidInput(
                "Specify a peer name".to_string(),
            ));
        }

        let session_address = self.resolve_peer_fingerprint(peer)?;

        if !self.lotl.has_session(session_address.clone()) {
            return Err(SignalBridgeError::SessionNotFound(format!(
                "Establish a session with {} before sending messages",
                peer
            )));
        }

        self.peer_nostr_pubkey(&session_address)?;

        let event_json = self
            .lotl
            .wrap_for_nostr(&session_address, plaintext, &self.nostr_config)
            .await?;

        let timestamp = unix_time_ms()? as i64;

        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        if let Err(e) =
            message_history::store_outgoing_message(&conn, &session_address, timestamp, plaintext)
        {
            eprintln!("Warning: Failed to store outgoing message: {}", e);
        }

        Ok(event_json)
    }

    /// Unwraps a gift-wrap event, returning `None` if it holds no new message for us
    pub async fn unwrap_message(
        &mut self,
        event_json: &str,
    ) -> Result<Option<ReceivedMessage>, SignalBridgeError> {
        let message = match self
            .lotl
            .unwrap_from_nostr(event_json, &self.nostr_config)
            .await?
        {
            NostrUnwrapResult::Message(message) => message,
            NostrUnwrapResult::AlreadyProcessed | NostrUnwrapResult::NotLotl => return Ok(None),
        };

        if message.is_new_contact {
            let nostr_pubkey = self.peer_nostr_pubkey(&message.fingerprint)?;
            let auto_alias = format!("Unknown-{}", &nostr_pubkey[..8]);
            self.assign_contact_alias(&message.fingerprint, &auto_alias)?;
        }

        // A sender whose clock runs ahead must not pin their message to the end of the conversation
        let timestamp = message.sent_at_ms.min(unix_time_ms()?);

        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        if let Err(e) = message_history::store_incoming_message(
            &conn,
            &message.fingerprint,
            timestamp as i64,
            &message.plaintext,
            message.pre_key_consumed,
            message.pre_key_consumed,
        ) {
            eprintln!("Warning: Failed to store incoming message: {}", e);
        }

        Ok(Some(ReceivedMessage {
            sender_rdx: message.fingerprint,
            plaintext: message.plaintext,
            timestamp,
            should_republish_bundle: message.pre_key_consumed,
        }))
    }

    pub async fn generate_pre_key_bundle(&mut self) -> Result<NostrBundleInfo, SignalBridgeError> {
        Ok(self.lotl.generate_nostr_bundle(&self.nostr_config).await?)
    }

    pub async fn clear_peer_session(&mut self, peer: &str) -> Result<(), SignalBridgeError> {
        if peer.is_empty() {
            return Err(SignalBridgeError::InvalidInput(
                "Specify a peer name".to_string(),
            ));
        }
        self.lotl.delete_session(peer.to_string()).await?;
        println!("Cleared session for peer: {}", peer);
        Ok(())
    }

    pub async fn clear_all_sessions(&mut self) -> Result<(), SignalBridgeError> {
        let storage = self
            .lotl
            .storage_mut()
            .ok_or_else(|| SignalBridgeError::Storage("Storage not initialized".to_string()))?;

        let session_count = storage.session_store().session_count().await;
        let identity_count = storage.identity_store().identity_count().await;

        if session_count > 0 || identity_count > 0 {
            storage.session_store().clear_all_sessions().await?;
            storage.identity_store().clear_all_identities().await?;
            println!(
                "Cleared all {} sessions and {} peer identities",
                session_count, identity_count
            );
        }
        Ok(())
    }

    pub async fn reset_identity(&mut self) -> Result<(), SignalBridgeError> {
        println!("WARNING: Resetting identity - all existing sessions will be invalidated");

        self.clear_all_sessions().await?;

        let storage = self
            .lotl
            .storage_mut()
            .ok_or_else(|| SignalBridgeError::Storage("Storage not initialized".to_string()))?;

        storage.pre_key_store().clear_all_pre_keys().await?;
        storage
            .signed_pre_key_store()
            .clear_all_signed_pre_keys()
            .await?;
        storage
            .kyber_pre_key_store()
            .clear_all_kyber_pre_keys()
            .await?;
        storage.identity_store().clear_local_identity().await?;

        // Re-create lotl to regenerate identity
        let config = self.lotl.config().clone();
        self.lotl = Lotl::new(config).await?;

        println!("Identity reset complete - new identity generated with fresh keys");
        Ok(())
    }

    pub fn derive_nostr_keys(&self) -> Result<Keys, SignalBridgeError> {
        let nostr_keys = self.lotl.derive_nostr_keypair(&self.nostr_config)?;
        Ok(Keys::new(nostr_keys.secret_key))
    }

    /// Returns the Nostr public key (hex) that a peer has proven they own
    pub fn peer_nostr_pubkey(&self, peer: &str) -> Result<String, SignalBridgeError> {
        let fingerprint = self.resolve_peer_fingerprint(peer)?;
        self.lotl
            .get_peer_nostr_pubkey(&fingerprint)?
            .ok_or_else(|| {
                SignalBridgeError::SessionNotFound(format!(
                    "No verified Nostr key for {}. They need to publish a new identity",
                    peer
                ))
            })
    }

    /// Creates a subscription for messages to us
    ///
    /// Without an explicit `since_timestamp`, it starts from the last sync. That start is moved
    /// back, because senders randomize the public timestamps of their events.
    pub fn create_subscription_for_self(
        &self,
        subscription_id: &str,
        since_timestamp: u64,
    ) -> Result<String, SignalBridgeError> {
        let keys = self.derive_nostr_keys()?;
        let our_pubkey = keys.public_key().to_hex();

        let since = if since_timestamp > 0 {
            since_timestamp
        } else {
            self.messages_synced_at()?
                .saturating_sub(NOSTR_TIMESTAMP_JITTER.as_secs())
        };

        let mut filter = serde_json::json!({
            "kinds": [GIFT_WRAP_KIND],
            "#p": [our_pubkey]
        });

        if since > 0 {
            filter
                .as_object_mut()
                .unwrap()
                .insert("since".to_string(), serde_json::json!(since));
        }

        let subscription = serde_json::json!(["REQ", subscription_id, filter]);
        Ok(subscription.to_string())
    }

    pub async fn generate_prekey_bundle_announcement(
        &mut self,
        project_version: &str,
    ) -> Result<ffi::BundleInfo, SignalBridgeError> {
        let bundle = self.generate_pre_key_bundle().await?;

        let rdx_fingerprint = self.lotl.add_contact_from_nostr_bundle(
            &bundle.bytes,
            Some("self".to_string()),
            &self.nostr_config,
        )?;

        let bundle_base64 = base64::engine::general_purpose::STANDARD.encode(&bundle.bytes);
        let timestamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| SignalBridgeError::Protocol(e.to_string()))?
            .as_secs();

        let tags = vec![
            vec!["d".to_string(), "radix_prekey_bundle_v1".to_string()],
            vec!["rdx".to_string(), rdx_fingerprint.clone()],
            vec!["radix_version".to_string(), project_version.to_string()],
            vec!["bundle_timestamp".to_string(), timestamp.to_string()],
        ];

        let (pubkey, event_id, signature) =
            self.sign_nostr_event_internal(timestamp, 30078, tags, &bundle_base64)?;

        let event = serde_json::json!({
            "id": event_id,
            "pubkey": pubkey,
            "created_at": timestamp,
            "kind": 30078,
            "tags": [
                ["d", "radix_prekey_bundle_v1"],
                ["rdx", rdx_fingerprint],
                ["radix_version", project_version],
                ["bundle_timestamp", timestamp.to_string()],
            ],
            "content": bundle_base64,
            "sig": signature,
        });

        let announcement_json = serde_json::to_string(&event)
            .map_err(|e| SignalBridgeError::Serialization(e.to_string()))?;

        Ok(ffi::BundleInfo {
            announcement_json,
            pre_key_id: bundle.pre_key_id,
            signed_pre_key_id: bundle.signed_pre_key_id,
            kyber_pre_key_id: bundle.kyber_pre_key_id,
        })
    }

    pub fn generate_empty_bundle_announcement(
        &self,
        project_version: &str,
    ) -> Result<String, SignalBridgeError> {
        let timestamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|e| SignalBridgeError::Protocol(e.to_string()))?
            .as_secs();

        let tags = vec![
            vec!["d".to_string(), "radix_prekey_bundle_v1".to_string()],
            vec!["radix_version".to_string(), project_version.to_string()],
        ];

        let (pubkey, event_id, signature) =
            self.sign_nostr_event_internal(timestamp, 30078, tags, "")?;

        let event = serde_json::json!({
            "id": event_id,
            "pubkey": pubkey,
            "created_at": timestamp,
            "kind": 30078,
            "tags": [
                ["d", "radix_prekey_bundle_v1"],
                ["radix_version", project_version],
            ],
            "content": "",
            "sig": signature,
        });

        serde_json::to_string(&event).map_err(|e| SignalBridgeError::Serialization(e.to_string()))
    }

    pub async fn add_contact_and_establish_session(
        &mut self,
        bundle_bytes: &[u8],
        user_alias: Option<&str>,
    ) -> Result<String, SignalBridgeError> {
        if self.fingerprint_from_bundle(bundle_bytes)? == self.lotl.get_fingerprint()? {
            return Err(SignalBridgeError::InvalidInput(
                "Ignoring bundle from self".to_string(),
            ));
        }

        Ok(self
            .lotl
            .process_nostr_bundle(
                bundle_bytes,
                user_alias.map(str::to_string),
                &self.nostr_config,
            )
            .await?)
    }

    fn fingerprint_from_bundle(&self, bundle_bytes: &[u8]) -> Result<String, SignalBridgeError> {
        Ok(self
            .lotl
            .fingerprint_from_nostr_bundle(bundle_bytes, &self.nostr_config)?)
    }

    fn sign_nostr_event_internal(
        &self,
        created_at: u64,
        kind: u32,
        tags: Vec<Vec<String>>,
        content: &str,
    ) -> Result<(String, String, String), SignalBridgeError> {
        let keys = self.derive_nostr_keys()?;

        let nostr_tags: Vec<Tag> = tags
            .into_iter()
            .map(|tag_vec| {
                if tag_vec.is_empty() {
                    Tag::parse(&[""]).unwrap_or_else(|_| Tag::parse(&["unknown"]).unwrap())
                } else {
                    Tag::parse(&tag_vec).unwrap_or_else(|_| Tag::parse(&["unknown"]).unwrap())
                }
            })
            .collect();

        let event = EventBuilder::new(Kind::Custom(kind as u16), content, nostr_tags)
            .custom_created_at(nostr::Timestamp::from(created_at))
            .to_event(&keys)
            .map_err(|e| SignalBridgeError::Protocol(format!("Failed to create event: {}", e)))?;

        Ok((
            keys.public_key().to_hex(),
            event.id.to_hex(),
            event.sig.to_string(),
        ))
    }

    pub fn generate_node_fingerprint(&self) -> Result<String, SignalBridgeError> {
        Ok(self.lotl.get_fingerprint()?)
    }

    pub fn lookup_contact(&self, identifier: &str) -> Result<ffi::ContactInfo, SignalBridgeError> {
        // Try direct fingerprint lookup
        if let Some(contact) = self.lotl.lookup_contact(identifier)? {
            let nostr_pubkey = self
                .lotl
                .get_peer_nostr_pubkey(&contact.fingerprint)?
                .unwrap_or_default();
            let has_session = self.lotl.has_session(contact.fingerprint.clone());

            return Ok(ffi::ContactInfo {
                rdx_fingerprint: contact.fingerprint,
                nostr_pubkey,
                user_alias: contact.user_alias.unwrap_or_default(),
                has_active_session: has_session,
            });
        }

        // Try alias lookup
        let contacts = self.lotl.list_contacts()?;
        for contact in &contacts {
            if contact.user_alias.as_deref() == Some(identifier) {
                let nostr_pubkey = self
                    .lotl
                    .get_peer_nostr_pubkey(&contact.fingerprint)?
                    .unwrap_or_default();
                let has_session = self.lotl.has_session(contact.fingerprint.clone());

                return Ok(ffi::ContactInfo {
                    rdx_fingerprint: contact.fingerprint.clone(),
                    nostr_pubkey,
                    user_alias: contact.user_alias.clone().unwrap_or_default(),
                    has_active_session: has_session,
                });
            }
        }

        // Try nostr pubkey lookup
        // Query DB in a scoped block, then call has_session after releasing the lock
        // to avoid deadlocking on the non-reentrant Mutex.
        let nostr_lookup_result = {
            let conn = self.lotl.connection();
            let conn = conn.lock().unwrap();
            if let Some(fingerprint) =
                lotl::integrations::nostr::get_fingerprint_by_nostr_pubkey(&conn, identifier)?
            {
                lotl::contact_manager::lookup_contact(&conn, &fingerprint)?.map(|contact| {
                    let nostr_pubkey =
                        lotl::integrations::nostr::get_nostr_pubkey(&conn, &contact.fingerprint)
                            .ok()
                            .flatten()
                            .unwrap_or_default();
                    (contact, nostr_pubkey)
                })
            } else {
                None
            }
        };

        if let Some((contact, nostr_pubkey)) = nostr_lookup_result {
            let has_session = self.lotl.has_session(contact.fingerprint.clone());
            return Ok(ffi::ContactInfo {
                rdx_fingerprint: contact.fingerprint,
                nostr_pubkey,
                user_alias: contact.user_alias.unwrap_or_default(),
                has_active_session: has_session,
            });
        }

        Err(SignalBridgeError::InvalidInput(format!(
            "Contact not found: {}",
            identifier
        )))
    }

    pub fn assign_contact_alias(
        &self,
        identifier: &str,
        new_alias: &str,
    ) -> Result<(), SignalBridgeError> {
        let contact_info = self.lookup_contact(identifier)?;

        // Check if alias is already taken by a different contact
        let contacts = self.lotl.list_contacts()?;
        for contact in &contacts {
            if contact.user_alias.as_deref() == Some(new_alias)
                && contact.fingerprint != contact_info.rdx_fingerprint
            {
                return Err(SignalBridgeError::InvalidInput(format!(
                    "Alias '{}' is already assigned to another contact",
                    new_alias
                )));
            }
        }

        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        lotl::contact_manager::update_contact_alias(
            &conn,
            &contact_info.rdx_fingerprint,
            Some(new_alias),
        )?;

        Ok(())
    }

    pub fn list_contacts(&self) -> Result<Vec<ffi::ContactInfo>, SignalBridgeError> {
        let contacts = self.lotl.list_contacts()?;
        let mut result = Vec::with_capacity(contacts.len());

        for contact in contacts {
            let nostr_pubkey = self
                .lotl
                .get_peer_nostr_pubkey(&contact.fingerprint)?
                .unwrap_or_default();
            let has_session = self.lotl.has_session(contact.fingerprint.clone());

            result.push(ffi::ContactInfo {
                rdx_fingerprint: contact.fingerprint,
                nostr_pubkey,
                user_alias: contact.user_alias.unwrap_or_default(),
                has_active_session: has_session,
            });
        }

        Ok(result)
    }

    pub async fn perform_key_maintenance(
        &mut self,
    ) -> Result<ffi::KeyMaintenanceResult, SignalBridgeError> {
        let result = self.lotl.perform_key_maintenance().await?;
        Ok(ffi::KeyMaintenanceResult {
            signed_pre_key_rotated: result.signed_pre_key_rotated,
            kyber_pre_key_rotated: result.kyber_pre_key_rotated,
            pre_keys_replenished: result.pre_keys_generated > 0,
        })
    }

    /// Resolves a peer identifier (fingerprint, alias, or nostr pubkey) to a fingerprint
    fn resolve_peer_fingerprint(&self, peer: &str) -> Result<String, SignalBridgeError> {
        if self.lotl.lookup_contact(peer)?.is_some() {
            return Ok(peer.to_string());
        }

        match self.lookup_contact(peer) {
            Ok(contact) => Ok(contact.rdx_fingerprint),
            Err(_) => Ok(peer.to_string()),
        }
    }
}

fn unix_time_ms() -> Result<u64, SignalBridgeError> {
    Ok(SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis() as u64)
}

// --- Error types ---

#[derive(Debug, thiserror::Error)]
pub enum SignalBridgeError {
    #[error("Storage error: {0}")]
    Storage(String),
    #[error("Signal Protocol error: {0}")]
    Protocol(String),
    #[error("Serialization error: {0}")]
    Serialization(String),
    #[error("Invalid input: {0}")]
    InvalidInput(String),
    #[error("{0}")]
    SessionNotFound(String),
    #[error("Key derivation error: {0}")]
    KeyDerivation(String),
}

impl From<lotl::error::LotlError> for SignalBridgeError {
    fn from(err: lotl::error::LotlError) -> Self {
        SignalBridgeError::Storage(err.to_string())
    }
}

impl From<libsignal_protocol::SignalProtocolError> for SignalBridgeError {
    fn from(err: libsignal_protocol::SignalProtocolError) -> Self {
        SignalBridgeError::Protocol(err.to_string())
    }
}

impl From<std::time::SystemTimeError> for SignalBridgeError {
    fn from(err: std::time::SystemTimeError) -> Self {
        SignalBridgeError::Protocol(err.to_string())
    }
}

impl From<rusqlite::Error> for SignalBridgeError {
    fn from(err: rusqlite::Error) -> Self {
        SignalBridgeError::Storage(err.to_string())
    }
}

impl From<Box<dyn std::error::Error>> for SignalBridgeError {
    fn from(err: Box<dyn std::error::Error>) -> Self {
        SignalBridgeError::Storage(err.to_string())
    }
}

impl From<std::io::Error> for SignalBridgeError {
    fn from(err: std::io::Error) -> Self {
        SignalBridgeError::Storage(format!("Filesystem error: {}", err))
    }
}

// --- CXX bridge (unchanged) ---

#[cxx::bridge(namespace = "radix_relay")]
#[allow(clippy::clone_on_copy)] // triggered by code cxx generates for derive(Clone)
mod ffi {
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    #[repr(u8)]
    pub enum MessageDirection {
        Incoming = 0,
        Outgoing = 1,
    }

    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    #[repr(u8)]
    pub enum MessageType {
        Text = 0,
        BundleAnnouncement = 1,
        System = 2,
    }

    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    #[repr(u8)]
    pub enum DeliveryStatus {
        Pending = 0,
        Sent = 1,
        Delivered = 2,
        Failed = 3,
    }

    #[derive(Clone, Debug)]
    pub struct ContactInfo {
        pub rdx_fingerprint: String,
        pub nostr_pubkey: String,
        pub user_alias: String,
        pub has_active_session: bool,
    }

    #[derive(Clone, Debug, Default)]
    pub struct KeyMaintenanceResult {
        pub signed_pre_key_rotated: bool,
        pub kyber_pre_key_rotated: bool,
        pub pre_keys_replenished: bool,
    }

    /// Outcome of unwrapping an event. The other fields are empty if `has_message` is false.
    #[derive(Clone, Debug, Default)]
    pub struct UnwrapResult {
        pub has_message: bool,
        pub sender_rdx: String,
        pub plaintext: Vec<u8>,
        pub timestamp: u64,
        pub should_republish_bundle: bool,
    }

    #[derive(Clone, Debug)]
    pub struct BundleInfo {
        pub announcement_json: String,
        pub pre_key_id: u32,
        pub signed_pre_key_id: u32,
        pub kyber_pre_key_id: u32,
    }

    #[derive(Clone, Debug)]
    pub struct PreKeyBundleWithMetadata {
        pub bundle_bytes: Vec<u8>,
        pub pre_key_id: u32,
        pub signed_pre_key_id: u32,
        pub kyber_pre_key_id: u32,
    }

    #[derive(Clone, Debug)]
    pub struct StoredMessage {
        pub id: i64,
        pub conversation_id: i64,
        pub direction: MessageDirection,
        pub timestamp: u64,
        pub message_type: MessageType,
        pub content: String,
        pub delivery_status: DeliveryStatus,
        pub was_prekey_message: bool,
        pub session_established: bool,
    }

    #[derive(Clone, Debug)]
    pub struct Conversation {
        pub id: i64,
        pub rdx_fingerprint: String,
        pub last_message_timestamp: u64,
        pub unread_count: u32,
        pub archived: bool,
    }

    extern "Rust" {
        type SignalBridge;

        fn new_signal_bridge(db_path: &str) -> Result<Box<SignalBridge>>;

        fn wrap_message(bridge: &mut SignalBridge, peer: &str, plaintext: &[u8]) -> Result<String>;

        fn unwrap_message(bridge: &mut SignalBridge, event_json: &str) -> Result<UnwrapResult>;

        fn generate_pre_key_bundle(bridge: &mut SignalBridge) -> Result<PreKeyBundleWithMetadata>;

        fn clear_peer_session(bridge: &mut SignalBridge, peer: &str) -> Result<()>;

        fn clear_all_sessions(bridge: &mut SignalBridge) -> Result<()>;

        fn reset_identity(bridge: &mut SignalBridge) -> Result<()>;

        fn generate_node_fingerprint(bridge: &mut SignalBridge) -> Result<String>;

        fn sign_nostr_event(bridge: &mut SignalBridge, event_json: &str) -> Result<String>;

        fn create_subscription_for_self(
            bridge: &mut SignalBridge,
            subscription_id: &str,
            since_timestamp: u64,
        ) -> Result<String>;

        fn record_messages_synced(bridge: &mut SignalBridge, timestamp: u64) -> Result<()>;

        fn lookup_contact(bridge: &mut SignalBridge, identifier: &str) -> Result<ContactInfo>;

        fn assign_contact_alias(
            bridge: &mut SignalBridge,
            identifier: &str,
            new_alias: &str,
        ) -> Result<()>;

        fn list_contacts(bridge: &mut SignalBridge) -> Result<Vec<ContactInfo>>;

        fn generate_prekey_bundle_announcement(
            bridge: &mut SignalBridge,
            project_version: &str,
        ) -> Result<BundleInfo>;

        fn generate_empty_bundle_announcement(
            bridge: &mut SignalBridge,
            project_version: &str,
        ) -> Result<String>;

        fn add_contact_and_establish_session(
            bridge: &mut SignalBridge,
            bundle_bytes: &[u8],
            user_alias: &str,
        ) -> Result<String>;

        fn add_contact_and_establish_session_from_base64(
            bridge: &mut SignalBridge,
            bundle_base64: &str,
            user_alias: &str,
        ) -> Result<String>;

        fn extract_rdx_from_bundle(
            bridge: &mut SignalBridge,
            bundle_bytes: &[u8],
        ) -> Result<String>;

        fn extract_rdx_from_bundle_base64(
            bridge: &mut SignalBridge,
            bundle_base64: &str,
        ) -> Result<String>;

        fn perform_key_maintenance(bridge: &mut SignalBridge) -> Result<KeyMaintenanceResult>;

        fn record_published_bundle(
            bridge: &mut SignalBridge,
            pre_key_id: u32,
            signed_pre_key_id: u32,
            kyber_pre_key_id: u32,
        ) -> Result<()>;

        fn get_conversations(
            bridge: &mut SignalBridge,
            include_archived: bool,
        ) -> Result<Vec<Conversation>>;

        fn get_conversation_messages(
            bridge: &mut SignalBridge,
            rdx_fingerprint: &str,
            limit: u32,
            offset: u32,
        ) -> Result<Vec<StoredMessage>>;

        fn mark_conversation_read(bridge: &mut SignalBridge, rdx_fingerprint: &str) -> Result<()>;

        fn mark_conversation_read_up_to(
            bridge: &mut SignalBridge,
            rdx_fingerprint: &str,
            up_to_timestamp: u64,
        ) -> Result<()>;

        fn delete_message(bridge: &mut SignalBridge, message_id: i64) -> Result<()>;

        fn delete_conversation(bridge: &mut SignalBridge, rdx_fingerprint: &str) -> Result<()>;

        fn get_unread_count(bridge: &mut SignalBridge, rdx_fingerprint: &str) -> Result<u32>;
    }
}

// --- FFI wrapper functions ---

pub fn new_signal_bridge(db_path: &str) -> Result<Box<SignalBridge>, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    let bridge = rt.block_on(SignalBridge::new(db_path))?;
    Ok(Box::new(bridge))
}

pub fn wrap_message(
    bridge: &mut SignalBridge,
    peer: &str,
    plaintext: &[u8],
) -> Result<String, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    Ok(rt.block_on(bridge.wrap_message(peer, plaintext))?)
}

pub fn unwrap_message(
    bridge: &mut SignalBridge,
    event_json: &str,
) -> Result<ffi::UnwrapResult, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    let received = rt.block_on(bridge.unwrap_message(event_json))?;
    Ok(
        received.map_or_else(ffi::UnwrapResult::default, |message| ffi::UnwrapResult {
            has_message: true,
            sender_rdx: message.sender_rdx,
            plaintext: message.plaintext,
            timestamp: message.timestamp,
            should_republish_bundle: message.should_republish_bundle,
        }),
    )
}

pub fn generate_pre_key_bundle(
    bridge: &mut SignalBridge,
) -> Result<ffi::PreKeyBundleWithMetadata, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    let bundle = rt.block_on(bridge.generate_pre_key_bundle())?;
    Ok(ffi::PreKeyBundleWithMetadata {
        bundle_bytes: bundle.bytes,
        pre_key_id: bundle.pre_key_id,
        signed_pre_key_id: bundle.signed_pre_key_id,
        kyber_pre_key_id: bundle.kyber_pre_key_id,
    })
}

pub fn clear_peer_session(
    bridge: &mut SignalBridge,
    peer: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    rt.block_on(bridge.clear_peer_session(peer))
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn clear_all_sessions(bridge: &mut SignalBridge) -> Result<(), Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    rt.block_on(bridge.clear_all_sessions())
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn reset_identity(bridge: &mut SignalBridge) -> Result<(), Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    rt.block_on(bridge.reset_identity())
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn perform_key_maintenance(
    bridge: &mut SignalBridge,
) -> Result<ffi::KeyMaintenanceResult, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    rt.block_on(bridge.perform_key_maintenance())
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn record_published_bundle(
    bridge: &mut SignalBridge,
    pre_key_id: u32,
    signed_pre_key_id: u32,
    kyber_pre_key_id: u32,
) -> Result<(), Box<dyn std::error::Error>> {
    bridge.record_published_bundle(pre_key_id, signed_pre_key_id, kyber_pre_key_id)?;
    Ok(())
}

pub fn generate_node_fingerprint(
    bridge: &mut SignalBridge,
) -> Result<String, Box<dyn std::error::Error>> {
    bridge
        .generate_node_fingerprint()
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn sign_nostr_event(
    bridge: &mut SignalBridge,
    event_json: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    let mut event: serde_json::Value = serde_json::from_str(event_json)?;

    let created_at = event["created_at"].as_u64().ok_or("Missing created_at")?;
    let kind = event["kind"].as_u64().ok_or("Missing kind")? as u32;
    let content = event["content"].as_str().ok_or("Missing content")?;

    let tags_array = event["tags"].as_array().ok_or("Missing tags")?;
    let tags: Vec<Vec<String>> = tags_array
        .iter()
        .map(|tag| {
            tag.as_array()
                .unwrap_or(&vec![])
                .iter()
                .map(|v| v.as_str().unwrap_or("").to_string())
                .collect()
        })
        .collect();

    let (pubkey, event_id, signature) =
        bridge.sign_nostr_event_internal(created_at, kind, tags, content)?;

    event["pubkey"] = serde_json::Value::String(pubkey);
    event["id"] = serde_json::Value::String(event_id);
    event["sig"] = serde_json::Value::String(signature);

    serde_json::to_string(&event).map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn create_subscription_for_self(
    bridge: &mut SignalBridge,
    subscription_id: &str,
    since_timestamp: u64,
) -> Result<String, Box<dyn std::error::Error>> {
    bridge
        .create_subscription_for_self(subscription_id, since_timestamp)
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn record_messages_synced(
    bridge: &mut SignalBridge,
    timestamp: u64,
) -> Result<(), Box<dyn std::error::Error>> {
    bridge
        .record_messages_synced(timestamp)
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn lookup_contact(
    bridge: &mut SignalBridge,
    identifier: &str,
) -> Result<ffi::ContactInfo, Box<dyn std::error::Error>> {
    bridge
        .lookup_contact(identifier)
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn assign_contact_alias(
    bridge: &mut SignalBridge,
    identifier: &str,
    new_alias: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    bridge
        .assign_contact_alias(identifier, new_alias)
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn list_contacts(
    bridge: &mut SignalBridge,
) -> Result<Vec<ffi::ContactInfo>, Box<dyn std::error::Error>> {
    bridge
        .list_contacts()
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn generate_prekey_bundle_announcement(
    bridge: &mut SignalBridge,
    project_version: &str,
) -> Result<ffi::BundleInfo, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    rt.block_on(bridge.generate_prekey_bundle_announcement(project_version))
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn generate_empty_bundle_announcement(
    bridge: &mut SignalBridge,
    project_version: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    bridge
        .generate_empty_bundle_announcement(project_version)
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn add_contact_and_establish_session(
    bridge: &mut SignalBridge,
    bundle_bytes: &[u8],
    user_alias: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    let alias = if user_alias.is_empty() {
        None
    } else {
        Some(user_alias)
    };
    rt.block_on(bridge.add_contact_and_establish_session(bundle_bytes, alias))
        .map_err(|e| -> Box<dyn std::error::Error> { Box::new(e) })
}

pub fn add_contact_and_establish_session_from_base64(
    bridge: &mut SignalBridge,
    bundle_base64: &str,
    user_alias: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    let bundle_bytes = base64::engine::general_purpose::STANDARD.decode(bundle_base64)?;
    add_contact_and_establish_session(bridge, &bundle_bytes, user_alias)
}

pub fn extract_rdx_from_bundle(
    bridge: &mut SignalBridge,
    bundle_bytes: &[u8],
) -> Result<String, Box<dyn std::error::Error>> {
    Ok(bridge.fingerprint_from_bundle(bundle_bytes)?)
}

pub fn extract_rdx_from_bundle_base64(
    bridge: &mut SignalBridge,
    bundle_base64: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    let bundle_bytes = base64::engine::general_purpose::STANDARD.decode(bundle_base64)?;
    extract_rdx_from_bundle(bridge, &bundle_bytes)
}

// --- Message history FFI wrappers ---

fn convert_stored_message(m: &StoredMessage) -> ffi::StoredMessage {
    ffi::StoredMessage {
        id: m.id,
        conversation_id: m.conversation_id,
        direction: match m.direction {
            MessageDirection::Received => ffi::MessageDirection::Incoming,
            MessageDirection::Sent => ffi::MessageDirection::Outgoing,
        },
        timestamp: m.timestamp as u64,
        message_type: match m.message_type {
            MessageType::Text => ffi::MessageType::Text,
            MessageType::BundleAnnouncement => ffi::MessageType::BundleAnnouncement,
            MessageType::System => ffi::MessageType::System,
        },
        content: String::from_utf8_lossy(&m.plaintext).to_string(),
        delivery_status: match m.delivery_status {
            DeliveryStatus::Pending => ffi::DeliveryStatus::Pending,
            DeliveryStatus::Sent => ffi::DeliveryStatus::Sent,
            DeliveryStatus::Delivered => ffi::DeliveryStatus::Delivered,
            DeliveryStatus::Failed => ffi::DeliveryStatus::Failed,
        },
        was_prekey_message: m.was_prekey_message,
        session_established: m.session_established,
    }
}

fn convert_conversation(c: &ExtendedConversationRecord) -> ffi::Conversation {
    ffi::Conversation {
        id: c.id,
        rdx_fingerprint: c.fingerprint.clone(),
        last_message_timestamp: c.last_message_timestamp as u64,
        unread_count: c.unread_count,
        archived: c.archived,
    }
}

pub fn get_conversations(
    bridge: &mut SignalBridge,
    include_archived: bool,
) -> Result<Vec<ffi::Conversation>, Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    let conversations = message_history::get_conversations(&conn, include_archived)?;
    Ok(conversations.iter().map(convert_conversation).collect())
}

pub fn get_conversation_messages(
    bridge: &mut SignalBridge,
    rdx_fingerprint: &str,
    limit: u32,
    offset: u32,
) -> Result<Vec<ffi::StoredMessage>, Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    let messages =
        message_history::get_conversation_messages(&conn, rdx_fingerprint, limit, offset)?;
    Ok(messages.iter().map(convert_stored_message).collect())
}

pub fn mark_conversation_read(
    bridge: &mut SignalBridge,
    rdx_fingerprint: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    message_history::mark_conversation_read(&conn, rdx_fingerprint)?;
    Ok(())
}

pub fn mark_conversation_read_up_to(
    bridge: &mut SignalBridge,
    rdx_fingerprint: &str,
    up_to_timestamp: u64,
) -> Result<(), Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    message_history::mark_conversation_read_up_to(&conn, rdx_fingerprint, up_to_timestamp as i64)?;
    Ok(())
}

pub fn delete_message(
    bridge: &mut SignalBridge,
    message_id: i64,
) -> Result<(), Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    message_history::delete_message(&conn, message_id)?;
    Ok(())
}

pub fn delete_conversation(
    bridge: &mut SignalBridge,
    rdx_fingerprint: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    message_history::delete_conversation(&conn, rdx_fingerprint)?;
    Ok(())
}

pub fn get_unread_count(
    bridge: &mut SignalBridge,
    rdx_fingerprint: &str,
) -> Result<u32, Box<dyn std::error::Error>> {
    let conn = bridge.lotl.connection();
    let conn = conn.lock().unwrap();
    let count = message_history::get_unread_count(&conn, rdx_fingerprint)?;
    Ok(count)
}

// --- Tests (FFI integration only, lotl internals tested by lotl) ---

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn test_alice_bob_wrap_unwrap() -> Result<(), Box<dyn std::error::Error>> {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis();

        let alice_db = temp_dir.join(format!("test_alice_bob_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_bob_alice_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await?;
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await?;

        let bob_bundle = bob.generate_pre_key_bundle().await?.bytes;
        let alice_bundle = alice.generate_pre_key_bundle().await?.bytes;

        let bob_rdx = alice
            .add_contact_and_establish_session(&bob_bundle, Some("bob"))
            .await?;
        let alice_rdx = bob
            .add_contact_and_establish_session(&alice_bundle, Some("alice"))
            .await?;

        let plaintext = b"Hello Bob! This is Alice.";
        let event = alice.wrap_message(&bob_rdx, plaintext).await?;
        let result = bob.unwrap_message(&event).await?.unwrap();

        assert_eq!(result.sender_rdx, alice_rdx);
        assert_eq!(plaintext.as_slice(), result.plaintext.as_slice());

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
        Ok(())
    }

    #[tokio::test]
    async fn test_fingerprint_has_rdx_prefix() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();

        let alice_db = temp_dir.join(format!("test_rdx_prefix_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_rdx_prefix_bob_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await.unwrap();
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await.unwrap();

        let bob_bundle = bob.generate_pre_key_bundle().await.unwrap().bytes;
        let bob_rdx = alice
            .add_contact_and_establish_session(&bob_bundle, Some("bob"))
            .await
            .unwrap();

        assert!(bob_rdx.starts_with("RDX:"));

        let node_fp = alice.generate_node_fingerprint().unwrap();
        assert!(node_fp.starts_with("RDX:"));

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
    }

    #[tokio::test]
    async fn test_contact_lookup_and_alias() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();

        let alice_db = temp_dir.join(format!("test_contact_alias_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_contact_alias_bob_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await.unwrap();
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await.unwrap();

        let bob_bundle = bob.generate_pre_key_bundle().await.unwrap().bytes;
        let bob_rdx = alice
            .add_contact_and_establish_session(&bob_bundle, None)
            .await
            .unwrap();

        let contact = alice.lookup_contact(&bob_rdx).unwrap();
        assert_eq!(contact.rdx_fingerprint, bob_rdx);
        assert!(contact.has_active_session);

        alice.assign_contact_alias(&bob_rdx, "bob").unwrap();
        let contact_by_alias = alice.lookup_contact("bob").unwrap();
        assert_eq!(contact_by_alias.rdx_fingerprint, bob_rdx);

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
    }

    #[tokio::test]
    async fn test_encrypt_empty_peer_name() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let db_path = temp_dir.join(format!("test_empty_peer_{}.db", ts));

        let mut bridge = SignalBridge::new(db_path.to_str().unwrap()).await.unwrap();
        let result = bridge.wrap_message("", b"test").await;
        assert!(result.is_err());

        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn test_unwrap_malformed_event() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let db_path = temp_dir.join(format!("test_empty_event_{}.db", ts));

        let mut bridge = SignalBridge::new(db_path.to_str().unwrap()).await.unwrap();
        let result = bridge.unwrap_message("").await;
        assert!(result.is_err());

        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn test_session_not_found() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let db_path = temp_dir.join(format!("test_no_session_{}.db", ts));

        let mut bridge = SignalBridge::new(db_path.to_str().unwrap()).await.unwrap();
        let result = bridge.wrap_message("unknown_peer", b"test").await;
        assert!(result.is_err());

        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn test_bundle_announcement_includes_rdx_tag() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let db_path = temp_dir.join(format!("test_announcement_{}.db", ts));

        let mut bridge = SignalBridge::new(db_path.to_str().unwrap()).await.unwrap();
        let bundle_info = bridge
            .generate_prekey_bundle_announcement("1.0.0-test")
            .await
            .unwrap();

        let event: serde_json::Value =
            serde_json::from_str(&bundle_info.announcement_json).unwrap();
        assert_eq!(event["kind"], 30078);

        let tags = event["tags"].as_array().unwrap();
        let rdx_tag = tags.iter().find(|t| t[0] == "rdx").unwrap();
        assert!(rdx_tag[1].as_str().unwrap().starts_with("RDX:"));

        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn test_empty_bundle_announcement() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let db_path = temp_dir.join(format!("test_empty_announcement_{}.db", ts));

        let bridge = SignalBridge::new(db_path.to_str().unwrap()).await.unwrap();
        let json = bridge.generate_empty_bundle_announcement("0.4.0").unwrap();
        let event: serde_json::Value = serde_json::from_str(&json).unwrap();

        assert_eq!(event["kind"].as_u64().unwrap(), 30078);
        assert_eq!(event["content"].as_str().unwrap(), "");
        assert!(!event["tags"]
            .as_array()
            .unwrap()
            .iter()
            .any(|t| t[0] == "rdx"));

        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn test_extract_rdx_from_bundle() {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_millis();
        let alice_db = temp_dir.join(format!("test_extract_alice_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_extract_bob_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await.unwrap();
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await.unwrap();

        let bob_bundle = bob.generate_pre_key_bundle().await.unwrap().bytes;
        let extracted = extract_rdx_from_bundle(&mut alice, &bob_bundle).unwrap();
        assert!(extracted.starts_with("RDX:"));

        let bob_rdx = alice
            .add_contact_and_establish_session(&bob_bundle, Some("bob"))
            .await
            .unwrap();
        assert_eq!(extracted, bob_rdx);

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
    }

    #[tokio::test]
    async fn test_bidirectional_message_exchange() -> Result<(), Box<dyn std::error::Error>> {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis();
        let alice_db = temp_dir.join(format!("test_bidi_alice_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_bidi_bob_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await?;
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await?;

        let bob_nostr = bob.derive_nostr_keys()?.public_key().to_string();

        let alice_bundle = alice.generate_pre_key_bundle().await?.bytes;
        let alice_rdx = bob
            .add_contact_and_establish_session(&alice_bundle, Some("Alice"))
            .await?;

        // Bob sends first (PreKeySignalMessage)
        let msg1 = b"Hello Alice!";
        let event1 = bob.wrap_message(&alice_rdx, msg1).await?;
        let result1 = alice.unwrap_message(&event1).await?.unwrap();
        assert_eq!(result1.plaintext, msg1);
        assert!(result1.should_republish_bundle);

        // Alice replies (session created from decrypting Bob's PreKeySignalMessage)
        let bob_contact = alice.lookup_contact(&bob_nostr)?;
        let msg2 = b"Hi Bob!";
        let event2 = alice
            .wrap_message(&bob_contact.rdx_fingerprint, msg2)
            .await?;
        let result2 = bob.unwrap_message(&event2).await?.unwrap();
        assert_eq!(result2.plaintext, msg2);

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
        Ok(())
    }

    #[tokio::test]
    async fn test_message_history_stored() -> Result<(), Box<dyn std::error::Error>> {
        let temp_dir = std::env::temp_dir();
        let ts = SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis();
        let alice_db = temp_dir.join(format!("test_history_alice_{}.db", ts));
        let bob_db = temp_dir.join(format!("test_history_bob_{}.db", ts));

        let mut alice = SignalBridge::new(alice_db.to_str().unwrap()).await?;
        let mut bob = SignalBridge::new(bob_db.to_str().unwrap()).await?;

        let alice_bundle = alice.generate_pre_key_bundle().await?.bytes;
        let alice_rdx = bob
            .add_contact_and_establish_session(&alice_bundle, Some("Alice"))
            .await?;

        let plaintext = b"Test outgoing message";
        let _event = bob.wrap_message(&alice_rdx, plaintext).await?;

        let conn = bob.lotl.connection();
        let conn = conn.lock().unwrap();
        let messages = message_history::get_conversation_messages(&conn, &alice_rdx, 10, 0)?;
        assert_eq!(messages.len(), 1);
        assert_eq!(messages[0].direction, MessageDirection::Sent);

        let _ = std::fs::remove_file(&alice_db);
        let _ = std::fs::remove_file(&bob_db);
        Ok(())
    }

    #[tokio::test]
    async fn test_message_subscription_allows_for_randomized_timestamps(
    ) -> Result<(), Box<dyn std::error::Error>> {
        let ts = SystemTime::now().duration_since(UNIX_EPOCH)?.as_millis();
        let db_path = std::env::temp_dir().join(format!("test_subscription_{}.db", ts));
        let bridge = SignalBridge::new(db_path.to_str().unwrap()).await?;
        let filter = |since| -> Result<serde_json::Value, Box<dyn std::error::Error>> {
            let json = bridge.create_subscription_for_self("id", since)?;
            Ok(serde_json::from_str::<serde_json::Value>(&json)?[2].clone())
        };

        assert_eq!(filter(0)?["kinds"], serde_json::json!([1059]));
        assert!(filter(0)?.get("since").is_none());

        let synced_at = 1_700_000_000;
        bridge.record_messages_synced(synced_at)?;
        assert_eq!(
            filter(0)?["since"],
            synced_at - NOSTR_TIMESTAMP_JITTER.as_secs()
        );
        assert_eq!(filter(synced_at)?["since"], synced_at);

        let _ = std::fs::remove_file(&db_path);
        Ok(())
    }

    #[test]
    fn test_error_types() {
        let err = SignalBridgeError::Storage("test".to_string());
        assert_eq!(err.to_string(), "Storage error: test");

        let err = SignalBridgeError::Protocol("test".to_string());
        assert_eq!(err.to_string(), "Signal Protocol error: test");

        let err = SignalBridgeError::SessionNotFound("test".to_string());
        assert_eq!(err.to_string(), "test");
    }
}
