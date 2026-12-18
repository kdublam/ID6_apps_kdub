//! Pure-Rust SSH client using `russh` with legacy OpenSSH 5.2 algorithms enabled.
//!
//! Used on Windows (where OpenSSH has no `ControlMaster` multiplexing and Unix `SSH_ASKPASS`
//! scripts do not apply). Compiled on all targets so `cargo test` on macOS verifies it too.

#![cfg_attr(unix, allow(dead_code))]

use crate::session::{DEFAULT_PASSWORD, EXTRA_PATH, MAX_OUTPUT};
use russh::client::{self, AuthResult, Config, GexParams, Handle, KeyboardInteractiveAuthResponse};
use russh::keys::{Algorithm, HashAlg, PublicKeyOrCertificate};
use russh::{ChannelMsg, Disconnect, Preferred};
use std::borrow::Cow;
use std::net::{IpAddr, Ipv4Addr, SocketAddr};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
const CHUNK_SIZE: usize = 16 * 1024;

pub struct Connection {
    ip: Ipv4Addr,
    handle: Handle<VerifiedHandler>,
    rt: tokio::runtime::Runtime,
}

impl Drop for Connection {
    fn drop(&mut self) {
        let _ = self
            .rt
            .block_on(tokio::time::timeout(
                Duration::from_secs(2),
                self.handle.disconnect(Disconnect::ByApplication, "", "en"),
            ));
    }
}

/// Algorithm preferences covering both modern servers and the head unit's OpenSSH 5.2 (SHA-1).
///
/// Fixed-group DH (`DH_G14_*`, `DH_G1_SHA1`) is placed ahead of `DH_GEX_*` because OpenSSH 5.2
/// on QNX NBT Evo has no large `/etc/ssh/moduli` file and falls back to a 2048-bit (or smaller)
/// prime during DH-GEX, which triggers `Key exchange init failed` against `russh`'s default
/// 3072-bit GEX minimum.
pub fn legacy_preferred() -> Preferred {
    Preferred {
        kex: Cow::Borrowed(&[
            russh::kex::CURVE25519,
            russh::kex::CURVE25519_PRE_RFC_8731,
            russh::kex::DH_G14_SHA256,
            russh::kex::DH_G14_SHA1,
            russh::kex::DH_G1_SHA1,
            russh::kex::DH_GEX_SHA256,
            russh::kex::DH_GEX_SHA1,
        ]),
        key: Cow::Borrowed(&[
            Algorithm::Ed25519,
            Algorithm::Rsa { hash: Some(HashAlg::Sha512) },
            Algorithm::Rsa { hash: Some(HashAlg::Sha256) },
            Algorithm::Rsa { hash: None },
        ]),
        cipher: Cow::Borrowed(&[
            russh::cipher::AES_128_CTR,
            russh::cipher::AES_256_CTR,
            russh::cipher::AES_128_CBC,
            russh::cipher::AES_256_CBC,
            russh::cipher::TRIPLE_DES_CBC,
        ]),
        mac: Cow::Borrowed(&[
            russh::mac::HMAC_SHA256,
            russh::mac::HMAC_SHA512,
            russh::mac::HMAC_SHA1,
        ]),
        ..Preferred::DEFAULT
    }
}

fn legacy_gex() -> GexParams {
    // Lower the GEX floor from russh's default 3072 bits to 2048 bits (matching OpenSSH)
    // in case a unit ever falls back to DH-GEX.
    GexParams::for_client_config(2048, 2048, 8192).expect("valid 2048..=8192 GEX params")
}

fn client_config() -> Arc<Config> {
    Arc::new(Config {
        inactivity_timeout: None,
        keepalive_interval: Some(Duration::from_secs(10)),
        keepalive_max: 6,
        preferred: legacy_preferred(),
        gex: legacy_gex(),
        ..Config::default()
    })
}

fn new_probe_runtime() -> Result<tokio::runtime::Runtime, String> {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .map_err(|e| format!("cannot start async SSH runtime: {e}"))
}

fn new_session_runtime() -> Result<tokio::runtime::Runtime, String> {
    tokio::runtime::Builder::new_multi_thread()
        .worker_threads(1)
        .enable_all()
        .build()
        .map_err(|e| format!("cannot start async SSH runtime: {e}"))
}

fn fingerprint_of(key: &PublicKeyOrCertificate) -> String {
    key.public_key().fingerprint(HashAlg::Sha256).to_string()
}

struct ProbeHandler {
    captured: Arc<Mutex<Option<String>>>,
}

impl client::Handler for ProbeHandler {
    type Error = russh::Error;

    async fn check_server_key(&mut self, key: &PublicKeyOrCertificate) -> Result<bool, Self::Error> {
        if let Ok(mut guard) = self.captured.lock() {
            *guard = Some(fingerprint_of(key));
        }
        // Reject after capturing the key so probing never proceeds to authentication.
        Ok(false)
    }
}

struct VerifiedHandler {
    expected: String,
    mismatch: Arc<Mutex<Option<String>>>,
}

impl client::Handler for VerifiedHandler {
    type Error = russh::Error;

    async fn check_server_key(&mut self, key: &PublicKeyOrCertificate) -> Result<bool, Self::Error> {
        let actual = fingerprint_of(key);
        if actual == self.expected {
            Ok(true)
        } else {
            if let Ok(mut guard) = self.mismatch.lock() {
                *guard = Some(actual);
            }
            Ok(false)
        }
    }
}

/// Connects without authenticating and returns the server's SHA-256 host key fingerprint.
pub fn probe_host_key(ip: Ipv4Addr) -> Result<String, String> {
    crate::applog::line(&format!("probe host key {ip} (russh)"));
    let rt = new_probe_runtime()?;
    let captured = Arc::new(Mutex::new(None));
    let handler = ProbeHandler { captured: Arc::clone(&captured) };
    let addr = SocketAddr::new(IpAddr::V4(ip), 22);
    let connect_res = rt.block_on(tokio::time::timeout(CONNECT_TIMEOUT, client::connect(client_config(), addr, handler)));

    if let Ok(guard) = captured.lock() {
        if let Some(fp) = guard.as_ref() {
            return Ok(fp.clone());
        }
    }
    let (detail, log_detail) = match connect_res {
        Err(_) => ("timed out".to_string(), "timed out".to_string()),
        Ok(Err(e)) => (e.to_string(), format!("{e:?} ({e})")),
        Ok(Ok(_)) => ("no host key was received".to_string(), "no host key was received".to_string()),
    };
    crate::applog::line(&format!("probe host key {ip} (russh) failed: {log_detail}"));
    Err(format!("cannot reach {ip}:22 ({detail}). SSH may be closed: enable it with an unlock tool first"))
}

async fn authenticate(handle: &mut Handle<VerifiedHandler>, password: &str) -> Result<(), String> {
    match handle.authenticate_password("root", password).await {
        Ok(AuthResult::Success) => return Ok(()),
        Ok(AuthResult::Failure { .. }) | Err(_) => {}
    }
    // Fallback to keyboard-interactive (some OpenSSH configs wrap password auth in PAM/kbd-int).
    let mut resp = handle
        .authenticate_keyboard_interactive_start("root", None)
        .await
        .map_err(|e| format!("SSH login failed: {e}"))?;
    for _ in 0..4 {
        match resp {
            KeyboardInteractiveAuthResponse::Success => return Ok(()),
            KeyboardInteractiveAuthResponse::Failure { .. } => break,
            KeyboardInteractiveAuthResponse::InfoRequest { prompts, .. } => {
                let answers = vec![password.to_string(); prompts.len()];
                resp = handle
                    .authenticate_keyboard_interactive_respond(answers)
                    .await
                    .map_err(|e| format!("SSH login failed: {e}"))?;
            }
        }
    }
    Err("SSH login failed. If this unit uses a different password, enter it".into())
}

/// Requires the host key to match `expected`, opens one persistent multiplexed session, and verifies login.
pub fn connect(ip: Ipv4Addr, expected: &str, password: Option<&str>) -> Result<Connection, String> {
    let password = password.filter(|p| !p.is_empty()).unwrap_or(DEFAULT_PASSWORD).to_string();
    crate::applog::line(&format!("connect {ip} (russh): host key expected {expected}"));
    let rt = new_session_runtime()?;
    let mismatch = Arc::new(Mutex::new(None));
    let handler = VerifiedHandler {
        expected: expected.to_string(),
        mismatch: Arc::clone(&mismatch),
    };
    let addr = SocketAddr::new(IpAddr::V4(ip), 22);
    let mut handle = match rt.block_on(tokio::time::timeout(CONNECT_TIMEOUT, client::connect(client_config(), addr, handler))) {
        Ok(Ok(h)) => h,
        Ok(Err(e)) => {
            if mismatch.lock().ok().and_then(|g| g.clone()).is_some() {
                return Err("the host key changed since you confirmed it. Check the connection and retry".into());
            }
            crate::applog::line(&format!("connect {ip} (russh) failed: {e:?} ({e})"));
            return Err(format!("cannot reach {ip}:22 ({e}). SSH may be closed: enable it with an unlock tool first"));
        }
        Err(_) => return Err(format!("timed out connecting to {ip}:22")),
    };

    rt.block_on(authenticate(&mut handle, &password))?;
    let conn = Connection { ip, rt, handle };
    run(&conn, "true", false).map_err(|e| format!("SSH login failed: {e}. If this unit uses a different password, enter it"))?;
    Ok(conn)
}

async fn exec_async(handle: &Handle<VerifiedHandler>, command: &str, input: Option<&[u8]>) -> Result<Vec<u8>, String> {
    let mut channel = handle
        .channel_open_session()
        .await
        .map_err(|e| format!("cannot open SSH channel: {e}"))?;
    let wrapped = format!("PATH=\"$PATH:{EXTRA_PATH}\"; export PATH; {command}");
    channel
        .exec(true, wrapped)
        .await
        .map_err(|e| format!("cannot execute remote command: {e}"))?;

    if let Some(data) = input {
        for chunk in data.chunks(CHUNK_SIZE) {
            channel.data(chunk).await.map_err(|e| format!("upload failed: {e}"))?;
        }
    }
    let _ = channel.eof().await;

    let mut stdout = Vec::new();
    let mut stderr = Vec::new();
    let mut exit_code: Option<u32> = None;

    while let Some(msg) = channel.wait().await {
        match msg {
            ChannelMsg::Data { data } => {
                if (stdout.len() + data.len()) as u64 > MAX_OUTPUT {
                    let _ = channel.close().await;
                    return Err("returned more data than expected".into());
                }
                stdout.extend_from_slice(&data);
            }
            ChannelMsg::ExtendedData { data, ext } if ext == 1 => {
                let room = (64usize << 10).saturating_sub(stderr.len());
                let take = data.len().min(room);
                stderr.extend_from_slice(&data[..take]);
            }
            ChannelMsg::ExitStatus { exit_status } => {
                exit_code = Some(exit_status);
            }
            _ => {}
        }
    }

    match exit_code {
        Some(0) => Ok(stdout),
        Some(code) => Err(format!("exit status {code}: {}", String::from_utf8_lossy(&stderr).trim())),
        None => Err("ssh channel closed without exit status".into()),
    }
}

fn exec(conn: &Connection, command: &str, input: Option<&[u8]>) -> Result<Vec<u8>, String> {
    let started = Instant::now();
    let result = conn.rt.block_on(exec_async(&conn.handle, command, input));
    let sent = input
        .map(|d| {
            format!(
                ", {} bytes sent, script/first line: `{}`",
                d.len(),
                crate::applog::clip(&String::from_utf8_lossy(&d[..d.len().min(80)]).lines().next().unwrap_or(""))
            )
        })
        .unwrap_or_default();
    let outcome = match &result {
        Ok(out) => format!("ok, {} bytes received", out.len()),
        Err(e) => format!("FAILED: {}", crate::applog::clip(e)),
    };
    crate::applog::line(&format!(
        "ssh root@{} `{}`{sent} -> {outcome} ({} ms)",
        conn.ip,
        crate::applog::clip(command),
        started.elapsed().as_millis()
    ));
    result
}

pub fn run(conn: &Connection, command: &str, optional: bool) -> Result<Vec<u8>, String> {
    match exec(conn, command, None) {
        Err(_) if optional => Ok(vec![]),
        other => other.map_err(|e| format!("{command} failed over SSH: {e}")),
    }
}

pub fn run_input(conn: &Connection, command: &str, input: &[u8]) -> Result<Vec<u8>, String> {
    exec(conn, command, Some(input))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn legacy_preferred_covers_openssh_5_2() {
        let p = legacy_preferred();
        assert!(p.kex.contains(&russh::kex::DH_G14_SHA1));
        assert!(p.kex.contains(&russh::kex::DH_G1_SHA1));
        let pos = |k: &russh::kex::Name| p.kex.iter().position(|x| x == k).unwrap();
        assert!(pos(&russh::kex::DH_G14_SHA1) < pos(&russh::kex::DH_GEX_SHA256));
        assert!(pos(&russh::kex::DH_G1_SHA1) < pos(&russh::kex::DH_GEX_SHA256));
        assert!(p.key.contains(&Algorithm::Rsa { hash: None }));
        assert!(p.cipher.contains(&russh::cipher::AES_128_CBC));
        assert!(p.cipher.contains(&russh::cipher::TRIPLE_DES_CBC));
        assert!(p.mac.contains(&russh::mac::HMAC_SHA1));
        let gex = legacy_gex();
        assert_eq!(gex.min_group_size(), 2048);
    }
}
