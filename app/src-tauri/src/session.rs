//! SSH access to the head unit.
//!
//! - On macOS/Linux (`cfg(unix)`): uses the system `/usr/bin/ssh` with legacy SHA-1 options and a
//!   single multiplexed ControlMaster session per `Connection`.
//! - On Windows (`cfg(not(unix))`): uses the pure-Rust `russh` client in `session_russh.rs`, which
//!   also multiplexes over one persistent connection with legacy OpenSSH 5.2 algorithms enabled.

use std::net::Ipv4Addr;

/// Default root password of the head unit's temporary SSH. Used when the user does not enter one.
pub(crate) const DEFAULT_PASSWORD: &str = "ts&SK412";
pub(crate) const EXTRA_PATH: &str = "/bin:/usr/bin:/usr/sbin:/sbin:/usr/local/bin:/proc/boot";
pub(crate) const MAX_OUTPUT: u64 = 4 << 20;

pub fn enet_ip(value: &str) -> Result<Ipv4Addr, String> {
    let ip: Ipv4Addr = value.trim().parse().map_err(|_| "enter the head unit's IPv4 address".to_string())?;
    let o = ip.octets();
    if !ip.is_link_local() || o[2] == 0 || o[2] == 255 {
        return Err("use the head unit's wired 169.254.x.x ENET IP".into());
    }
    Ok(ip)
}

#[cfg(not(unix))]
pub use crate::session_russh::{connect, probe_host_key, run, run_input, Connection};

#[cfg(unix)]
mod unix_ssh {
    use super::{DEFAULT_PASSWORD, EXTRA_PATH, MAX_OUTPUT};
    use std::fs;
    use std::io::Read;
    use std::net::Ipv4Addr;
    use std::path::{Path, PathBuf};
    use std::process::{Child, Command, Stdio};
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::time::{Duration, Instant};

    const SSH: &str = "/usr/bin/ssh";
    const SSH_KEYGEN: &str = "/usr/bin/ssh-keygen";
    const LEGACY: [&str; 4] = [
        "HostKeyAlgorithms=+ssh-rsa",
        "KexAlgorithms=+diffie-hellman-group14-sha1,diffie-hellman-group1-sha1",
        "Ciphers=+aes128-cbc,aes256-cbc,3des-cbc",
        "MACs=+hmac-sha1,hmac-sha1-96",
    ];

    static NEXT_CTL: AtomicU64 = AtomicU64::new(1);

    pub struct Connection {
        ip: Ipv4Addr,
        control_sock: PathBuf,
        master: Child,
    }

    impl Drop for Connection {
        fn drop(&mut self) {
            let _ = Command::new(SSH)
                .arg("-S")
                .arg(&self.control_sock)
                .args(["-O", "exit", "-o", "LogLevel=ERROR"])
                .arg(format!("root@{}", self.ip))
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status();
            let _ = self.master.kill();
            let _ = self.master.wait();
            let _ = fs::remove_file(&self.control_sock);
        }
    }

    fn known_hosts_path(ip: Ipv4Addr) -> PathBuf {
        std::env::temp_dir().join(format!("id6-known-hosts-{ip}"))
    }

    fn control_sock_path() -> PathBuf {
        let n = NEXT_CTL.fetch_add(1, Ordering::Relaxed);
        PathBuf::from(format!("/tmp/id6-ctl-{}-{n}.sock", std::process::id()))
    }

    fn base_args(known_hosts: &Path, host_key_checking: &str) -> Vec<String> {
        let mut args = vec![
            "-o".to_string(),
            "ConnectTimeout=10".into(),
            "-o".into(),
            "ServerAliveInterval=10".into(),
            "-o".into(),
            "ServerAliveCountMax=6".into(),
            "-o".into(),
            "LogLevel=ERROR".into(),
            "-o".into(),
            format!("UserKnownHostsFile={}", known_hosts.display()),
            "-o".into(),
            format!("StrictHostKeyChecking={host_key_checking}"),
        ];
        for option in LEGACY {
            args.push("-o".into());
            args.push(option.into());
        }
        args
    }

    fn reach_error(ip: Ipv4Addr, stderr: &str) -> String {
        format!("cannot reach {ip}:22 ({}). SSH may be closed: enable it with an unlock tool first", stderr.trim())
    }

    fn parse_fingerprint(output: &str) -> Option<String> {
        output
            .lines()
            .next()?
            .split_whitespace()
            .nth(1)
            .filter(|f| f.starts_with("SHA256:"))
            .map(str::to_string)
    }

    fn fingerprint(known_hosts: &Path) -> Result<String, String> {
        let out = Command::new(SSH_KEYGEN)
            .arg("-lf")
            .arg(known_hosts)
            .output()
            .map_err(|e| format!("cannot run ssh-keygen: {e}"))?;
        parse_fingerprint(&String::from_utf8_lossy(&out.stdout)).ok_or_else(|| "no host key was received".to_string())
    }

    /// Connects without authenticating, stores the host key and returns its fingerprint for the user to confirm.
    pub fn probe_host_key(ip: Ipv4Addr) -> Result<String, String> {
        crate::applog::line(&format!("probe host key {ip}"));
        let known_hosts = known_hosts_path(ip);
        let _ = fs::remove_file(&known_hosts);
        let out = Command::new(SSH)
            .args(base_args(&known_hosts, "accept-new"))
            .args(["-o", "BatchMode=yes", "-o", "PreferredAuthentications=none"])
            .arg(format!("root@{ip}"))
            .arg("true")
            .stdin(Stdio::null())
            .output()
            .map_err(|e| format!("cannot run ssh: {e}"))?;
        if !known_hosts.exists() {
            return Err(reach_error(ip, &String::from_utf8_lossy(&out.stderr)));
        }
        fingerprint(&known_hosts)
    }

    fn write_askpass(ip: Ipv4Addr) -> Result<PathBuf, String> {
        use std::io::Write;
        use std::os::unix::fs::OpenOptionsExt;
        let n = NEXT_CTL.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!("id6-askpass-{}-{n}-{ip}.sh", std::process::id()));
        let _ = fs::remove_file(&path);
        let mut file = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o700)
            .open(&path)
            .map_err(|e| e.to_string())?;
        file.write_all(b"#!/bin/sh\nprintf '%s\\n' \"$ID6_SSH_PASSWORD\"\n").map_err(|e| e.to_string())?;
        Ok(path)
    }

    /// Requires the host key to match `expected`, opens a single multiplexed SSH master, and checks login.
    pub fn connect(ip: Ipv4Addr, expected: &str, password: Option<&str>) -> Result<Connection, String> {
        let known_hosts = known_hosts_path(ip);
        if !known_hosts.exists() || fingerprint(&known_hosts)? != expected {
            return Err("the host key changed since you confirmed it. Check the connection and retry".into());
        }
        let password = password.filter(|p| !p.is_empty()).unwrap_or(DEFAULT_PASSWORD).to_string();
        let askpass = write_askpass(ip)?;
        let control_sock = control_sock_path();
        let _ = fs::remove_file(&control_sock);
        crate::applog::line(&format!("connect {ip}: opening multiplexed master (host key {expected})"));

        let mut master = Command::new(SSH)
            .args(base_args(&known_hosts, "yes"))
            .args(["-M", "-N", "-S"])
            .arg(&control_sock)
            .args(["-o", "BatchMode=no", "-o", "NumberOfPasswordPrompts=1"])
            .args(["-o", "PreferredAuthentications=password,keyboard-interactive"])
            .env("SSH_ASKPASS", &askpass)
            .env("SSH_ASKPASS_REQUIRE", "force")
            .env("ID6_SSH_PASSWORD", &password)
            .arg(format!("root@{ip}"))
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| {
                let _ = fs::remove_file(&askpass);
                format!("cannot run ssh: {e}")
            })?;

        let deadline = Instant::now() + Duration::from_secs(15);
        let mut ready = false;
        while Instant::now() < deadline {
            if control_sock.exists() {
                ready = true;
                break;
            }
            if let Ok(Some(status)) = master.try_wait() {
                let mut stderr = String::new();
                if let Some(mut s) = master.stderr.take() {
                    let _ = s.read_to_string(&mut stderr);
                }
                let _ = fs::remove_file(&askpass);
                let _ = fs::remove_file(&control_sock);
                return Err(format!(
                    "SSH login failed (exit {}): {}. If this unit uses a different password, enter it",
                    status.code().unwrap_or(-1),
                    stderr.trim()
                ));
            }
            std::thread::sleep(Duration::from_millis(25));
        }
        let _ = fs::remove_file(&askpass);
        if !ready {
            let _ = master.kill();
            let _ = master.wait();
            let mut stderr = String::new();
            if let Some(mut s) = master.stderr.take() {
                let _ = s.read_to_string(&mut stderr);
            }
            let _ = fs::remove_file(&control_sock);
            return Err(format!("timed out connecting to {ip}:22 ({})", stderr.trim()));
        }

        let conn = Connection { ip, control_sock, master };
        run(&conn, "true", false).map_err(|e| format!("SSH login failed: {e}. If this unit uses a different password, enter it"))?;
        Ok(conn)
    }

    fn exec(conn: &Connection, command: &str, input: Option<&[u8]>) -> Result<Vec<u8>, String> {
        let started = Instant::now();
        let result = exec_inner(conn, command, input);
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
        crate::applog::line(&format!("ssh root@{} `{}`{sent} -> {outcome} ({} ms)", conn.ip, crate::applog::clip(command), started.elapsed().as_millis()));
        result
    }

    fn exec_inner(conn: &Connection, command: &str, input: Option<&[u8]>) -> Result<Vec<u8>, String> {
        let mut cmd = Command::new(SSH);
        cmd.arg("-S")
            .arg(&conn.control_sock)
            .args(["-o", "ControlMaster=no", "-o", "BatchMode=yes", "-o", "LogLevel=ERROR"]);
        let command = format!("PATH=\"$PATH:{EXTRA_PATH}\"; export PATH; {command}");
        let mut child = cmd
            .arg(format!("root@{}", conn.ip))
            .arg(command)
            .stdin(if input.is_some() { Stdio::piped() } else { Stdio::null() })
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("cannot run ssh: {e}"))?;
        let writer = input.and_then(|data| {
            let mut stdin = child.stdin.take()?;
            let data = data.to_vec();
            Some(std::thread::spawn(move || {
                use std::io::Write;
                let _ = stdin.write_all(&data);
            }))
        });
        let mut out = Vec::new();
        child
            .stdout
            .take()
            .ok_or("no output stream")?
            .take(MAX_OUTPUT + 1)
            .read_to_end(&mut out)
            .map_err(|e| e.to_string())?;
        if out.len() as u64 > MAX_OUTPUT {
            let _ = child.kill();
            let _ = child.wait();
            return Err("returned more data than expected".into());
        }
        let mut stderr = String::new();
        if let Some(s) = child.stderr.take() {
            let _ = s.take(64 << 10).read_to_string(&mut stderr);
        }
        let status = child.wait().map_err(|e| e.to_string())?;
        if let Some(w) = writer {
            let _ = w.join();
        }
        match status.code() {
            Some(0) => Ok(out),
            Some(code) => Err(format!("exit status {code}: {}", stderr.trim())),
            None => Err("ssh was terminated".into()),
        }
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
        fn parses_keygen_fingerprint() {
            let line = "2048 SHA256:ccBSjAKu0zGcw8z2GuJpODkfbHkHFg+6hJRdU9HjB2Q 169.254.199.99 (RSA)\n";
            assert_eq!(
                parse_fingerprint(line).as_deref(),
                Some("SHA256:ccBSjAKu0zGcw8z2GuJpODkfbHkHFg+6hJRdU9HjB2Q")
            );
            assert_eq!(parse_fingerprint(""), None);
        }

        #[test]
        fn legacy_options_cover_the_unit() {
            assert!(LEGACY.iter().any(|o| o.contains("ssh-rsa")));
            assert!(LEGACY.iter().any(|o| o.contains("diffie-hellman-group14-sha1")));
        }

        #[test]
        fn control_socket_path_fits_unix_limit() {
            let p = control_sock_path();
            assert!(p.to_string_lossy().len() < 80);
        }
    }
}

#[cfg(unix)]
pub use unix_ssh::{connect, probe_host_key, run, run_input, Connection};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn accepts_enet_ip() {
        assert!(enet_ip("169.254.10.3").is_ok());
    }

    #[test]
    fn rejects_non_link_local() {
        assert!(enet_ip("192.168.1.2").is_err());
    }
}
