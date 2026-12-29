//! Signal Protocol FFI bridge for Radix Relay
//!
//! Thin CXX wrapper around the lotl Signal Protocol library,
//! providing C++ interop for end-to-end encryption.

mod legacy_schema;

use base64::Engine;
use lotl::integrations::nostr::{
    NostrAnnouncement, NostrBundleInfo, NostrBundleState, NostrConfig, NostrHistoryPager,
    NostrReceiveResult, NostrVersionRequirement,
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
use std::collections::HashMap;
use std::time::{SystemTime, UNIX_EPOCH};

const RADIX_FINGERPRINT_SALT: &str = "radix-identity-fingerprint";
const RADIX_FINGERPRINT_PREFIX: &str = "RDX:";
const RADIX_NOSTR_DERIVATION_CONTEXT: &str = "radix_relay_nostr_derivation";
const RADIX_BUNDLE_TAG: &str = "radix_prekey_bundle_v1";
const RADIX_VERSION_TAG: &str = "radix_version";
/// Older releases cannot read gift-wrapped messages
const MINIMUM_BUNDLE_VERSION: &str = "0.6.0";
const GIFT_WRAP_KIND: u32 = 1059;

/// Main bridge between C++ and Rust Signal Protocol implementation.
/// Wraps the lotl library with Radix-specific configuration.
pub struct SignalBridge {
    lotl: Lotl,
    nostr_config: NostrConfig,
    /// By relay URL
    message_syncs: HashMap<String, MessageSync>,
}

/// Progress in fetching the messages that a relay has stored for us
struct MessageSync {
    /// When the first request was made, in seconds since the Unix epoch
    subscribed_at: u64,
    since: Option<u64>,
    pager: NostrHistoryPager,
}

/// Message unwrapped from a Nostr event
#[derive(Debug)]
pub struct ReceivedMessage {
    pub sender_rdx: String,
    pub plaintext: Vec<u8>,
    /// When the sender sent it, in milliseconds since the Unix epoch
    pub timestamp: u64,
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
        create_relay_table(&lotl)?;

        let nostr_config = NostrConfig {
            derivation_context: RADIX_NOSTR_DERIVATION_CONTEXT.to_string(),
            bundle_tag: RADIX_BUNDLE_TAG.to_string(),
        };

        Ok(Self {
            lotl,
            nostr_config,
            message_syncs: HashMap::new(),
        })
    }

    /// Stores a message in the history and in the queue of messages to send, both or neither
    ///
    /// It stays in the queue until a relay accepts it, also after a restart.
    pub fn queue_message(&self, peer: &str, plaintext: &[u8]) -> Result<(), SignalBridgeError> {
        if peer.is_empty() {
            return Err(SignalBridgeError::InvalidInput(
                "Specify a peer name".to_string(),
            ));
        }

        let fingerprint = self.resolve_peer_fingerprint(peer)?;

        if !self.lotl.has_session(fingerprint.clone()) {
            return Err(SignalBridgeError::SessionNotFound(format!(
                "Establish a session with {} before sending messages",
                peer
            )));
        }

        let nostr_pubkey = self.peer_nostr_pubkey(&fingerprint)?;
        let timestamp = unix_time_ms()? as i64;

        self.in_transaction(|| {
            let history_id = {
                let conn = self.lotl.connection();
                let conn = conn.lock().unwrap();
                message_history::store_outgoing_message(&conn, &fingerprint, timestamp, plaintext)?
            };
            self.lotl.queue_nostr_message(
                &nostr_pubkey,
                plaintext,
                Some(&history_id.to_string()),
            )?;
            Ok(())
        })
    }

    /// Returns every message that no relay has accepted, ready to publish
    ///
    /// Call this again before each attempt to publish. A message that waited for an hour is put
    /// into a new event, because its recipient may no longer look for the old one.
    pub async fn prepare_messages(&mut self) -> Result<ffi::PreparedMessages, SignalBridgeError> {
        let update = self
            .lotl
            .prepare_queued_nostr_messages(&[], &self.nostr_config)
            .await?;

        let recipients: HashMap<i64, String> = self
            .lotl
            .queued_nostr_messages()?
            .into_iter()
            .map(|message| (message.queue_id, message.recipient))
            .collect();
        let mut ready = Vec::new();
        for event in update.ready {
            ready.push(ffi::OutgoingMessage {
                peer_rdx: self.fingerprint_of_nostr_pubkey(&recipients[&event.queue_id])?,
                event_id: event.event_id,
                event_json: event.event_json,
            });
        }

        let mut failed = Vec::new();
        for message in update.failed {
            let status = DeliveryStatus::Failed;
            failed.push(ffi::FailedMessage {
                peer_rdx: self.set_delivery_status(message.reference.as_deref(), status)?,
                reason: message.reason,
            });
        }
        Ok(ffi::PreparedMessages { ready, failed })
    }

    /// Records that a relay has accepted an event
    ///
    /// Returns the recipient's fingerprint, or `None` if the event holds no message of ours that
    /// was still waiting.
    pub fn record_message_accepted(
        &self,
        event_id: &str,
    ) -> Result<Option<String>, SignalBridgeError> {
        let Some(message) = self.lotl.record_nostr_message_accepted(event_id)? else {
            return Ok(None);
        };
        self.set_delivery_status(message.reference.as_deref(), DeliveryStatus::Sent)?;
        Ok(Some(self.fingerprint_of_nostr_pubkey(&message.recipient)?))
    }

    /// Updates a message in the history, and returns its recipient's fingerprint
    ///
    /// The fingerprint is empty if the user has deleted the message meanwhile.
    fn set_delivery_status(
        &self,
        history_id: Option<&str>,
        status: DeliveryStatus,
    ) -> Result<String, SignalBridgeError> {
        let Some(history_id) = history_id.and_then(|id| id.parse().ok()) else {
            return Ok(String::new());
        };
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        message_history::update_delivery_status(&conn, history_id, status)?;
        Ok(message_history::get_message(&conn, history_id)
            .map(|message| message.fingerprint)
            .unwrap_or_default())
    }

    fn fingerprint_of_nostr_pubkey(&self, nostr_pubkey: &str) -> Result<String, SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        Ok(
            lotl::integrations::nostr::get_fingerprint_by_nostr_pubkey(&conn, nostr_pubkey)?
                .unwrap_or_default(),
        )
    }

    /// Deletes a conversation, including its messages that were not sent yet
    pub fn delete_conversation(&self, fingerprint: &str) -> Result<(), SignalBridgeError> {
        if let Some(nostr_pubkey) = self.lotl.get_peer_nostr_pubkey(fingerprint)? {
            self.lotl.remove_queued_nostr_messages_for(&nostr_pubkey)?;
        }
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        Ok(message_history::delete_conversation(&conn, fingerprint)?)
    }

    /// Runs `work` so that either all of its changes to the database survive, or none
    fn in_transaction<T>(
        &self,
        work: impl FnOnce() -> Result<T, SignalBridgeError>,
    ) -> Result<T, SignalBridgeError> {
        self.execute("BEGIN IMMEDIATE")?;
        let result = work().and_then(|value| self.execute("COMMIT").map(|()| value));
        if result.is_err() {
            self.execute("ROLLBACK")?;
        }
        result
    }

    fn execute(&self, sql: &str) -> Result<(), SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        conn.execute_batch(sql)
            .map_err(|e| SignalBridgeError::Storage(e.to_string()))
    }

    /// Unwraps a gift-wrap event and stores its message, both or neither
    ///
    /// Returns `None` if the event holds no new message for us.
    pub async fn unwrap_message(
        &mut self,
        event_json: &str,
    ) -> Result<Option<ReceivedMessage>, SignalBridgeError> {
        let message = match self
            .lotl
            .receive_from_nostr(event_json, &self.nostr_config)
            .await?
        {
            NostrReceiveResult::Message { message, .. } => message,
            NostrReceiveResult::AlreadyProcessed | NostrReceiveResult::NotLotl => return Ok(None),
        };

        if message.is_new_contact {
            // The message is stored already, so it must reach the user even without an alias
            if let Err(e) = self.assign_automatic_alias(&message.fingerprint) {
                eprintln!("Warning: Failed to name a new contact: {}", e);
            }
        }

        Ok(Some(ReceivedMessage {
            sender_rdx: message.fingerprint,
            plaintext: message.plaintext,
            timestamp: message.sent_at_ms,
        }))
    }

    fn assign_automatic_alias(&self, fingerprint: &str) -> Result<(), SignalBridgeError> {
        let nostr_pubkey = self.peer_nostr_pubkey(fingerprint)?;
        self.assign_contact_alias(fingerprint, &format!("Unknown-{}", &nostr_pubkey[..8]))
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
        self.message_syncs.clear();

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

    /// Starts to fetch the messages that a relay has stored for us
    ///
    /// Returns the first request. It also subscribes to new messages. When the relay has delivered
    /// its stored events, pass them to [`continue_message_sync`](Self::continue_message_sync).
    pub fn start_message_sync(
        &mut self,
        relay_url: &str,
        subscription_id: &str,
    ) -> Result<String, SignalBridgeError> {
        let since = self.lotl.nostr_subscription_start(relay_url)?;
        let sync = MessageSync {
            subscribed_at: unix_time_ms()? / 1000,
            since,
            pager: NostrHistoryPager::new(since),
        };
        self.message_syncs.insert(relay_url.to_string(), sync);
        self.message_request(subscription_id, since, None)
    }

    /// Returns the request for the next older messages, or `None` if the relay has delivered all
    ///
    /// `events` holds every event that the relay delivered for the last request. Pass them only
    /// after they were processed, because the relay is not asked for them again.
    pub fn continue_message_sync(
        &mut self,
        relay_url: &str,
        subscription_id: &str,
        events: &[String],
    ) -> Result<Option<String>, SignalBridgeError> {
        let Some(sync) = self.message_syncs.get_mut(relay_url) else {
            return Ok(None);
        };
        let since = sync.since;
        if let Some(until) = sync.pager.next_until(events) {
            return self
                .message_request(subscription_id, since, Some(until))
                .map(Some);
        }
        self.lotl.record_nostr_sync(relay_url, sync.subscribed_at)?;
        self.message_syncs.remove(relay_url);
        Ok(None)
    }

    fn message_request(
        &self,
        subscription_id: &str,
        since: Option<u64>,
        until: Option<u64>,
    ) -> Result<String, SignalBridgeError> {
        let our_pubkey = self.derive_nostr_keys()?.public_key().to_hex();
        let mut filter = serde_json::json!({ "kinds": [GIFT_WRAP_KIND], "#p": [our_pubkey] });
        for (name, limit) in [("since", since), ("until", until)] {
            if let Some(limit) = limit {
                filter[name] = limit.into();
            }
        }
        Ok(serde_json::json!(["REQ", subscription_id, filter]).to_string())
    }

    pub async fn generate_prekey_bundle_announcement(
        &mut self,
        project_version: &str,
    ) -> Result<ffi::BundleInfo, SignalBridgeError> {
        let timestamp = unix_time_ms()? / 1000;
        let tags = [
            vec!["rdx".to_string(), self.lotl.get_fingerprint()?],
            version_tag(project_version),
            vec!["bundle_timestamp".to_string(), timestamp.to_string()],
        ];
        let announcement = self
            .lotl
            .announce_nostr_bundle(&tags, &self.nostr_config)
            .await?;

        self.lotl.add_contact_from_nostr_bundle(
            &announcement.bundle.bytes,
            Some("self".to_string()),
            &self.nostr_config,
        )?;

        Ok(ffi::BundleInfo {
            announcement_json: announcement.event_json,
            signed_pre_key_id: announcement.bundle.signed_pre_key_id,
            kyber_pre_key_id: announcement.bundle.kyber_pre_key_id,
        })
    }

    pub fn generate_empty_bundle_announcement(
        &self,
        project_version: &str,
    ) -> Result<String, SignalBridgeError> {
        Ok(self
            .lotl
            .withdraw_nostr_bundle(&[version_tag(project_version)], &self.nostr_config)?)
    }

    /// Returns our bundle announcement or its withdrawal, unless the relay has accepted it already
    pub fn announcement_for_relay(
        &self,
        relay_url: &str,
    ) -> Result<Option<String>, SignalBridgeError> {
        Ok(self
            .lotl
            .nostr_announcement_for_relay(relay_url, &self.nostr_config)?)
    }

    /// Records that a relay accepted an event from
    /// [`announcement_for_relay`](Self::announcement_for_relay)
    pub fn record_announcement_accepted(
        &self,
        relay_url: &str,
        event_id: &str,
    ) -> Result<(), SignalBridgeError> {
        Ok(self
            .lotl
            .record_nostr_announcement_accepted(relay_url, event_id)?)
    }

    /// Stores the URL of a relay that the user has added
    pub fn save_relay(&self, relay_url: &str) -> Result<(), SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        conn.execute(
            "INSERT OR IGNORE INTO saved_relays (url) VALUES (?1)",
            [relay_url],
        )
        .map_err(|e| SignalBridgeError::Storage(e.to_string()))?;
        Ok(())
    }

    /// Removes the URL of a relay that the user has removed
    pub fn forget_relay(&self, relay_url: &str) -> Result<(), SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        conn.execute("DELETE FROM saved_relays WHERE url = ?1", [relay_url])
            .map_err(|e| SignalBridgeError::Storage(e.to_string()))?;
        Ok(())
    }

    /// Returns the URLs of the saved relays, in the order in which the user added them
    pub fn saved_relays(&self) -> Result<Vec<String>, SignalBridgeError> {
        let conn = self.lotl.connection();
        let conn = conn.lock().unwrap();
        let read = || {
            conn.prepare("SELECT url FROM saved_relays ORDER BY id")?
                .query_map([], |row| row.get(0))?
                .collect::<Result<_, _>>()
        };
        read().map_err(|e: rusqlite::Error| SignalBridgeError::Storage(e.to_string()))
    }

    /// Checks whether the user wants to be found, but our bundle does not hold our newest keys
    pub fn needs_new_bundle(&self) -> Result<bool, SignalBridgeError> {
        Ok(match self.lotl.nostr_bundle_state(&self.nostr_config)? {
            NostrBundleState::NeedsReplacing => true,
            NostrBundleState::Current | NostrBundleState::Withdrawn => false,
            NostrBundleState::NeverAnnounced => {
                // All that versions before 0.7 stored about a bundle is a contact for ourselves
                let own_fingerprint = self.lotl.get_fingerprint()?;
                self.lotl.lookup_contact(&own_fingerprint)?.is_some()
            }
        })
    }

    /// Checks a bundle announcement that a relay delivered
    pub fn read_bundle_announcement(
        &self,
        event_json: &str,
    ) -> Result<ffi::BundleAnnouncement, SignalBridgeError> {
        let required_version = NostrVersionRequirement {
            tag: RADIX_VERSION_TAG.to_string(),
            minimum: MINIMUM_BUNDLE_VERSION.to_string(),
        };
        let announcement =
            self.lotl
                .read_nostr_announcement(event_json, &required_version, &self.nostr_config)?;

        Ok(match announcement {
            NostrAnnouncement::Published(bundle) => ffi::BundleAnnouncement {
                status: ffi::BundleStatus::Published,
                nostr_pubkey: bundle.author,
                rdx_fingerprint: bundle.fingerprint,
                bundle_base64: base64::engine::general_purpose::STANDARD.encode(&bundle.bytes),
                event_id: bundle.event_id,
            },
            // Whatever the author published before is gone from the relays
            NostrAnnouncement::Withdrawn { author }
            | NostrAnnouncement::Incompatible { author, .. } => ffi::BundleAnnouncement {
                nostr_pubkey: author,
                ..empty_announcement(ffi::BundleStatus::Removed)
            },
            NostrAnnouncement::Outdated | NostrAnnouncement::Ours | NostrAnnouncement::NotLotl => {
                empty_announcement(ffi::BundleStatus::Ignored)
            }
        })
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

    /// A message that must be published
    #[derive(Clone, Debug)]
    pub struct OutgoingMessage {
        pub peer_rdx: String,
        pub event_id: String,
        pub event_json: String,
    }

    /// A message that can never be sent
    #[derive(Clone, Debug)]
    pub struct FailedMessage {
        pub peer_rdx: String,
        pub reason: String,
    }

    #[derive(Clone, Debug)]
    pub struct PreparedMessages {
        pub ready: Vec<OutgoingMessage>,
        pub failed: Vec<FailedMessage>,
    }

    /// Outcome of unwrapping an event. The other fields are empty if `has_message` is false.
    #[derive(Clone, Debug, Default)]
    pub struct UnwrapResult {
        pub has_message: bool,
        pub sender_rdx: String,
        pub plaintext: Vec<u8>,
        pub timestamp: u64,
    }

    /// What a bundle announcement means for the bundles we know
    #[derive(Clone, Copy, Debug)]
    pub enum BundleStatus {
        Ignored = 0,
        Published = 1,
        Removed = 2,
    }

    /// Outcome of reading a bundle announcement
    ///
    /// Only a published bundle fills every field. A removed one has just its `nostr_pubkey`.
    #[derive(Clone, Debug)]
    pub struct BundleAnnouncement {
        pub status: BundleStatus,
        pub nostr_pubkey: String,
        pub rdx_fingerprint: String,
        pub bundle_base64: String,
        pub event_id: String,
    }

    #[derive(Clone, Debug)]
    pub struct BundleInfo {
        pub announcement_json: String,
        pub signed_pre_key_id: u32,
        pub kyber_pre_key_id: u32,
    }

    #[derive(Clone, Debug)]
    pub struct PreKeyBundleWithMetadata {
        pub bundle_bytes: Vec<u8>,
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

        fn queue_message(bridge: &mut SignalBridge, peer: &str, plaintext: &[u8]) -> Result<()>;

        fn prepare_messages(bridge: &mut SignalBridge) -> Result<PreparedMessages>;

        fn record_message_accepted(bridge: &mut SignalBridge, event_id: &str) -> Result<String>;

        fn unwrap_message(bridge: &mut SignalBridge, event_json: &str) -> Result<UnwrapResult>;

        fn generate_pre_key_bundle(bridge: &mut SignalBridge) -> Result<PreKeyBundleWithMetadata>;

        fn clear_peer_session(bridge: &mut SignalBridge, peer: &str) -> Result<()>;

        fn clear_all_sessions(bridge: &mut SignalBridge) -> Result<()>;

        fn reset_identity(bridge: &mut SignalBridge) -> Result<()>;

        fn generate_node_fingerprint(bridge: &mut SignalBridge) -> Result<String>;

        fn sign_nostr_event(bridge: &mut SignalBridge, event_json: &str) -> Result<String>;

        fn start_message_sync(
            bridge: &mut SignalBridge,
            relay_url: &str,
            subscription_id: &str,
        ) -> Result<String>;

        fn continue_message_sync(
            bridge: &mut SignalBridge,
            relay_url: &str,
            subscription_id: &str,
            events: Vec<String>,
        ) -> Result<String>;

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

        fn read_bundle_announcement(
            bridge: &mut SignalBridge,
            event_json: &str,
        ) -> Result<BundleAnnouncement>;

        fn announcement_for_relay(bridge: &mut SignalBridge, relay_url: &str) -> Result<String>;

        fn record_announcement_accepted(
            bridge: &mut SignalBridge,
            relay_url: &str,
            event_id: &str,
        ) -> Result<()>;

        fn needs_new_bundle(bridge: &mut SignalBridge) -> Result<bool>;

        fn save_relay(bridge: &mut SignalBridge, relay_url: &str) -> Result<()>;

        fn forget_relay(bridge: &mut SignalBridge, relay_url: &str) -> Result<()>;

        fn saved_relays(bridge: &mut SignalBridge) -> Result<Vec<String>>;

        fn perform_key_maintenance(bridge: &mut SignalBridge) -> Result<KeyMaintenanceResult>;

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

pub fn queue_message(
    bridge: &mut SignalBridge,
    peer: &str,
    plaintext: &[u8],
) -> Result<(), Box<dyn std::error::Error>> {
    Ok(bridge.queue_message(peer, plaintext)?)
}

pub fn prepare_messages(
    bridge: &mut SignalBridge,
) -> Result<ffi::PreparedMessages, Box<dyn std::error::Error>> {
    let rt = tokio::runtime::Runtime::new()?;
    Ok(rt.block_on(bridge.prepare_messages())?)
}

/// Returns an empty string if the event holds no message that was still waiting
pub fn record_message_accepted(
    bridge: &mut SignalBridge,
    event_id: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    Ok(bridge
        .record_message_accepted(event_id)?
        .unwrap_or_default())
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

pub fn start_message_sync(
    bridge: &mut SignalBridge,
    relay_url: &str,
    subscription_id: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    Ok(bridge.start_message_sync(relay_url, subscription_id)?)
}

/// Returns an empty string if the relay has delivered everything
pub fn continue_message_sync(
    bridge: &mut SignalBridge,
    relay_url: &str,
    subscription_id: &str,
    events: Vec<String>,
) -> Result<String, Box<dyn std::error::Error>> {
    Ok(bridge
        .continue_message_sync(relay_url, subscription_id, &events)?
        .unwrap_or_default())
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

pub fn read_bundle_announcement(
    bridge: &mut SignalBridge,
    event_json: &str,
) -> Result<ffi::BundleAnnouncement, Box<dyn std::error::Error>> {
    Ok(bridge.read_bundle_announcement(event_json)?)
}

/// Returns an empty string if the relay needs nothing
pub fn announcement_for_relay(
    bridge: &mut SignalBridge,
    relay_url: &str,
) -> Result<String, Box<dyn std::error::Error>> {
    Ok(bridge
        .announcement_for_relay(relay_url)?
        .unwrap_or_default())
}

pub fn record_announcement_accepted(
    bridge: &mut SignalBridge,
    relay_url: &str,
    event_id: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    Ok(bridge.record_announcement_accepted(relay_url, event_id)?)
}

pub fn needs_new_bundle(bridge: &mut SignalBridge) -> Result<bool, Box<dyn std::error::Error>> {
    Ok(bridge.needs_new_bundle()?)
}

pub fn save_relay(
    bridge: &mut SignalBridge,
    relay_url: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    Ok(bridge.save_relay(relay_url)?)
}

pub fn forget_relay(
    bridge: &mut SignalBridge,
    relay_url: &str,
) -> Result<(), Box<dyn std::error::Error>> {
    Ok(bridge.forget_relay(relay_url)?)
}

pub fn saved_relays(bridge: &mut SignalBridge) -> Result<Vec<String>, Box<dyn std::error::Error>> {
    Ok(bridge.saved_relays()?)
}

fn create_relay_table(lotl: &Lotl) -> Result<(), SignalBridgeError> {
    let conn = lotl.connection();
    let conn = conn.lock().unwrap();
    conn.execute_batch(
        "CREATE TABLE IF NOT EXISTS saved_relays (
             id INTEGER PRIMARY KEY AUTOINCREMENT,
             url TEXT NOT NULL UNIQUE
         )",
    )
    .map_err(|e| SignalBridgeError::Storage(e.to_string()))
}

fn empty_announcement(status: ffi::BundleStatus) -> ffi::BundleAnnouncement {
    ffi::BundleAnnouncement {
        status,
        nostr_pubkey: String::new(),
        rdx_fingerprint: String::new(),
        bundle_base64: String::new(),
        event_id: String::new(),
    }
}

fn version_tag(project_version: &str) -> Vec<String> {
    vec![RADIX_VERSION_TAG.to_string(), project_version.to_string()]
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
    Ok(bridge.delete_conversation(rdx_fingerprint)?)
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
    use lotl::integrations::nostr::NOSTR_TIMESTAMP_JITTER;
    use nostr::JsonUtil;

    const RELAY_A: &str = "wss://a.example";
    const RELAY_B: &str = "wss://b.example";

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

    fn unique_db_path(name: &str) -> String {
        let id: u64 = rand::random();
        let path = std::env::temp_dir().join(format!("test_{name}_{id}.db"));
        path.to_str().unwrap().to_string()
    }

    async fn announce(bridge: &mut SignalBridge, version: &str) -> String {
        bridge
            .generate_prekey_bundle_announcement(version)
            .await
            .unwrap()
            .announcement_json
    }

    fn event_id(event_json: &str) -> String {
        let event: serde_json::Value = serde_json::from_str(event_json).unwrap();
        event["id"].as_str().unwrap().to_string()
    }

    #[tokio::test]
    async fn announcements_are_read_only_if_they_are_genuine_and_the_latest() {
        let mut alice = SignalBridge::new(&unique_db_path("read_alice"))
            .await
            .unwrap();
        let mut bob = SignalBridge::new(&unique_db_path("read_bob"))
            .await
            .unwrap();
        let bob_pubkey = bob.derive_nostr_keys().unwrap().public_key().to_hex();
        let published = announce(&mut bob, "0.6.0").await;
        let withdrawn = bob.generate_empty_bundle_announcement("0.6.0").unwrap();

        let bundle = alice.read_bundle_announcement(&published).unwrap();
        assert_eq!(bundle.status, ffi::BundleStatus::Published);
        assert_eq!(bundle.nostr_pubkey, bob_pubkey);
        assert_eq!(bundle.event_id, event_id(&published));
        assert_eq!(
            bundle.rdx_fingerprint,
            bob.generate_node_fingerprint().unwrap()
        );
        let contact = establish_session(&mut alice, &bundle.bundle_base64);
        assert_eq!(contact.await, bundle.rdx_fingerprint);

        let forged = withdrawn.replace("\"content\":\"\"", "\"content\":\"forged\"");
        assert_ne!(forged, withdrawn);
        assert!(alice.read_bundle_announcement(&forged).is_err());

        let removal = alice.read_bundle_announcement(&withdrawn).unwrap();
        assert_eq!(removal.status, ffi::BundleStatus::Removed);
        assert_eq!(removal.nostr_pubkey, bob_pubkey);

        let replayed = alice.read_bundle_announcement(&published).unwrap();
        assert_eq!(replayed.status, ffi::BundleStatus::Ignored);

        let ours = announce(&mut alice, "0.6.0").await;
        let ours = alice.read_bundle_announcement(&ours).unwrap();
        assert_eq!(ours.status, ffi::BundleStatus::Ignored);
    }

    async fn establish_session(bridge: &mut SignalBridge, bundle_base64: &str) -> String {
        let bundle = base64::engine::general_purpose::STANDARD
            .decode(bundle_base64)
            .unwrap();
        bridge
            .add_contact_and_establish_session(&bundle, None)
            .await
            .unwrap()
    }

    #[tokio::test]
    async fn bundle_from_an_incompatible_release_removes_the_one_before() {
        let alice = SignalBridge::new(&unique_db_path("old_alice"))
            .await
            .unwrap();
        let mut bob = SignalBridge::new(&unique_db_path("old_bob")).await.unwrap();

        for (version, status) in [
            ("0.5.0", ffi::BundleStatus::Removed),
            ("0.6.0", ffi::BundleStatus::Published),
            ("0.7.0", ffi::BundleStatus::Published),
            ("unknown", ffi::BundleStatus::Removed),
        ] {
            let announcement = announce(&mut bob, version).await;
            let read = alice.read_bundle_announcement(&announcement).unwrap();
            assert_eq!(read.status, status, "version {version}");
        }
    }

    #[tokio::test]
    async fn saved_relays_survive_a_restart() {
        let db_path = unique_db_path("saved_relays");
        let bridge = SignalBridge::new(&db_path).await.unwrap();
        assert!(bridge.saved_relays().unwrap().is_empty());
        for relay in [RELAY_B, RELAY_A, "wss://c.example", RELAY_B] {
            bridge.save_relay(relay).unwrap();
        }
        bridge.forget_relay(RELAY_A).unwrap();
        bridge.forget_relay("wss://unknown.example").unwrap();
        drop(bridge);

        let bridge = SignalBridge::new(&db_path).await.unwrap();
        assert_eq!(bridge.saved_relays().unwrap(), [RELAY_B, "wss://c.example"]);
        let _ = std::fs::remove_file(&db_path);
    }

    #[tokio::test]
    async fn every_relay_gets_the_bundle_until_it_accepts_it() {
        let db_path = unique_db_path("publication");
        let mut bridge = SignalBridge::new(&db_path).await.unwrap();
        assert_eq!(bridge.announcement_for_relay(RELAY_A).unwrap(), None);
        assert!(!bridge.needs_new_bundle().unwrap(), "never published");

        let announcement = announce(&mut bridge, "0.6.0").await;
        bridge
            .record_announcement_accepted(RELAY_A, &event_id(&announcement))
            .unwrap();
        drop(bridge);

        let bridge = SignalBridge::new(&db_path).await.unwrap();
        assert_eq!(bridge.announcement_for_relay(RELAY_A).unwrap(), None);
        assert_eq!(
            bridge.announcement_for_relay(RELAY_B).unwrap(),
            Some(announcement)
        );
        assert!(!bridge.needs_new_bundle().unwrap());

        let withdrawal = bridge.generate_empty_bundle_announcement("0.6.0").unwrap();
        for relay in [RELAY_A, RELAY_B] {
            assert_eq!(
                bridge.announcement_for_relay(relay).unwrap().as_ref(),
                Some(&withdrawal)
            );
        }
        assert!(!bridge.needs_new_bundle().unwrap(), "withdrawn");
    }

    #[tokio::test]
    async fn bundle_can_be_used_by_any_number_of_contacts() {
        let mut alice = SignalBridge::new(&unique_db_path("used_alice"))
            .await
            .unwrap();
        let mut bob = SignalBridge::new(&unique_db_path("used_bob"))
            .await
            .unwrap();
        let announcement: serde_json::Value =
            serde_json::from_str(&announce(&mut bob, "0.6.0").await).unwrap();
        let bob_rdx =
            establish_session(&mut alice, announcement["content"].as_str().unwrap()).await;

        let event = alice.wrap_message(&bob_rdx, b"hello").await.unwrap();
        bob.unwrap_message(&event).await.unwrap().unwrap();
        assert!(!bob.needs_new_bundle().unwrap());
    }

    #[tokio::test]
    async fn bundle_published_before_lotl_kept_track_is_published_again() {
        let mut bridge = SignalBridge::new(&unique_db_path("upgrade")).await.unwrap();
        let bundle = bridge.generate_pre_key_bundle().await.unwrap();
        bridge
            .lotl
            .add_contact_from_nostr_bundle(
                &bundle.bytes,
                Some("self".to_string()),
                &bridge.nostr_config,
            )
            .unwrap();

        assert!(bridge.needs_new_bundle().unwrap());
    }

    fn filter_of(request: &str) -> serde_json::Value {
        serde_json::from_str::<serde_json::Value>(request).unwrap()[2].clone()
    }

    fn gift_wrap(created_at: u64) -> String {
        EventBuilder::new(Kind::GiftWrap, "", [])
            .custom_created_at(created_at.into())
            .to_event(&Keys::generate())
            .unwrap()
            .as_json()
    }

    #[tokio::test]
    async fn messages_are_requested_until_a_relay_has_delivered_all() {
        let mut bridge = SignalBridge::new(&unique_db_path("sync")).await.unwrap();
        let before = unix_time_ms().unwrap() / 1000;

        let filter = filter_of(&bridge.start_message_sync(RELAY_A, "first").unwrap());
        assert_eq!(filter["kinds"], serde_json::json!([1059]));
        assert!(filter.get("since").is_none() && filter.get("until").is_none());

        let page = [gift_wrap(3000), gift_wrap(2000)];
        let request = bridge
            .continue_message_sync(RELAY_A, "second", &page)
            .unwrap();
        assert_eq!(filter_of(&request.unwrap())["until"], 2000);
        assert!(
            filter_of(&bridge.start_message_sync(RELAY_A, "again").unwrap())
                .get("since")
                .is_none(),
            "not complete"
        );

        assert_eq!(
            bridge.continue_message_sync(RELAY_A, "last", &[]).unwrap(),
            None
        );
        let since = filter_of(&bridge.start_message_sync(RELAY_A, "next").unwrap())["since"]
            .as_u64()
            .unwrap();
        assert!(since >= before - NOSTR_TIMESTAMP_JITTER.as_secs());
        assert!(
            filter_of(&bridge.start_message_sync(RELAY_B, "other").unwrap())
                .get("since")
                .is_none(),
            "other relays are not synced"
        );
    }

    #[tokio::test]
    async fn message_that_cannot_be_stored_can_be_received_again() {
        let mut alice = SignalBridge::new(&unique_db_path("store_alice"))
            .await
            .unwrap();
        let mut bob = SignalBridge::new(&unique_db_path("store_bob"))
            .await
            .unwrap();
        let bundle = alice.generate_pre_key_bundle().await.unwrap().bytes;
        let alice_rdx = bob
            .add_contact_and_establish_session(&bundle, None)
            .await
            .unwrap();
        let event = bob.wrap_message(&alice_rdx, b"hello").await.unwrap();

        alice.break_inserts("messages");
        assert!(alice.unwrap_message(&event).await.is_err());

        alice.execute("DROP TRIGGER full").unwrap();
        let message = alice.unwrap_message(&event).await.unwrap().unwrap();
        assert_eq!(message.plaintext, b"hello");
        assert_eq!(alice.get_unread(&message.sender_rdx), 1);
    }

    /// Alice, Bob, and Bob's fingerprint in Alice's contacts
    async fn connected_pair(name: &str) -> (SignalBridge, SignalBridge, String) {
        let mut alice = SignalBridge::new(&unique_db_path(&format!("{name}_alice")))
            .await
            .unwrap();
        let mut bob = SignalBridge::new(&unique_db_path(&format!("{name}_bob")))
            .await
            .unwrap();
        let bundle = bob.generate_pre_key_bundle().await.unwrap().bytes;
        let fingerprint = alice
            .add_contact_and_establish_session(&bundle, Some("bob"))
            .await;
        (alice, bob, fingerprint.unwrap())
    }

    #[tokio::test]
    async fn queued_message_is_published_until_a_relay_accepts_it() {
        let (alice, mut bob, bob_rdx) = connected_pair("queue").await;
        alice.queue_message("bob", b"hello").unwrap();
        assert_eq!(alice.delivery_statuses(&bob_rdx), [DeliveryStatus::Pending]);

        let db_path = alice.lotl.config().db_path.clone();
        drop(alice);
        let mut alice = SignalBridge::new(&db_path).await.unwrap();
        let first = alice.prepare_messages().await.unwrap().ready;
        let second = alice.prepare_messages().await.unwrap().ready;
        assert_eq!(first.len(), 1);
        assert_eq!(first[0].peer_rdx, bob_rdx);
        assert_eq!(second[0].event_id, first[0].event_id);
        let received = bob
            .unwrap_message(&first[0].event_json)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(received.plaintext, b"hello");

        let accepted = alice.record_message_accepted(&first[0].event_id).unwrap();
        assert_eq!(accepted.as_ref(), Some(&bob_rdx));
        assert_eq!(alice.delivery_statuses(&bob_rdx), [DeliveryStatus::Sent]);
        assert!(alice.prepare_messages().await.unwrap().ready.is_empty());
        assert_eq!(
            alice.record_message_accepted(&first[0].event_id).unwrap(),
            None
        );
    }

    #[tokio::test]
    async fn message_that_cannot_be_queued_is_not_in_the_history_either() {
        let (alice, _bob, bob_rdx) = connected_pair("half").await;

        alice.break_inserts("nostr_outgoing_messages");
        assert!(alice.queue_message("bob", b"hello").is_err());
        assert!(alice.delivery_statuses(&bob_rdx).is_empty());

        alice.execute("DROP TRIGGER full").unwrap();
        alice.queue_message("bob", b"hello").unwrap();
        assert_eq!(alice.delivery_statuses(&bob_rdx).len(), 1);
    }

    #[tokio::test]
    async fn message_that_can_never_be_sent_is_marked_as_failed() {
        let (mut alice, _bob, bob_rdx) = connected_pair("failed").await;
        // libsignal refuses to encrypt for a contact whose identity key has changed
        alice
            .execute(
                "UPDATE identity_keys SET public_key = (SELECT public_key FROM local_identity)",
            )
            .unwrap();
        alice.queue_message("bob", b"hello").unwrap();

        let prepared = alice.prepare_messages().await.unwrap();

        assert!(prepared.ready.is_empty());
        assert_eq!(prepared.failed.len(), 1);
        assert_eq!(prepared.failed[0].peer_rdx, bob_rdx);
        assert!(!prepared.failed[0].reason.is_empty());
        assert_eq!(alice.delivery_statuses(&bob_rdx), [DeliveryStatus::Failed]);
    }

    #[tokio::test]
    async fn deleting_a_conversation_removes_its_unsent_messages() {
        let (mut alice, _bob, bob_rdx) = connected_pair("delete").await;
        alice.queue_message("bob", b"hello").unwrap();

        alice.delete_conversation(&bob_rdx).unwrap();

        assert!(alice.prepare_messages().await.unwrap().ready.is_empty());
    }

    impl SignalBridge {
        /// Queues a message and returns the event that holds it
        pub(crate) async fn wrap_message(
            &mut self,
            peer: &str,
            plaintext: &[u8],
        ) -> Result<String, SignalBridgeError> {
            self.queue_message(peer, plaintext)?;
            let event = self.prepare_messages().await?.ready.pop().unwrap();
            Ok(event.event_json)
        }

        fn break_inserts(&self, table: &str) {
            self.execute(&format!(
                "CREATE TRIGGER full BEFORE INSERT ON {table} BEGIN SELECT RAISE(ABORT, 'full'); END"
            ))
            .unwrap();
        }

        fn delivery_statuses(&self, fingerprint: &str) -> Vec<DeliveryStatus> {
            let conn = self.lotl.connection();
            let conn = conn.lock().unwrap();
            message_history::get_conversation_messages(&conn, fingerprint, 10, 0)
                .unwrap()
                .iter()
                .map(|message| message.delivery_status)
                .collect()
        }

        fn get_unread(&self, fingerprint: &str) -> u32 {
            let conn = self.lotl.connection();
            let conn = conn.lock().unwrap();
            message_history::get_unread_count(&conn, fingerprint).unwrap()
        }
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
