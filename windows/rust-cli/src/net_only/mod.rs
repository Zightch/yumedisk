//! `rust-cli_net-only` entry: network authentication / open probe.
//!
//! Uses only network-core probe, compact and this module's debug shell; it does
//! not open a BackendRust session, take the driver lock, or depend on the
//! generic host/startup driver logic.

use std::ffi::OsString;
use std::io;
use std::io::Write;

use compact::CompactSession;
use network_core::MAX_DATA_PLANE_RAW_BYTES;
use network_core::ServerUrl;
use network_core::SessionCloseReason;
use network_core::SessionMetadata;
use network_core::probe::AuthGrant;
use network_core::probe::ProbeConnection;
use network_core::probe::ProbeSession;

const USAGE: &str = "usage: rust-cli_net-only <server_url> <claim_code>";

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    let args = args
        .into_iter()
        .map(|value| {
            value
                .into_string()
                .map_err(|_| "non-utf8-argument".to_string())
        })
        .collect::<Result<Vec<_>, _>>()?;
    let (server_url, claim_code) = parse_args(&args)?;

    let connection = ProbeConnection::connect(&server_url).map_err(|error| error.to_string())?;

    let mut shell = DebugShell::new(connection, claim_code);
    println!("state=ready(rust-cli_net-only)");
    shell.print_state();
    shell.print_help();
    shell.run_loop()
}

fn parse_args(args: &[String]) -> Result<(ServerUrl, String), String> {
    if args.len() != 3 {
        return Err(USAGE.to_string());
    }
    let server_url = ServerUrl::parse(&args[1]).map_err(|error| error.to_string())?;
    Ok((server_url, args[2].clone()))
}

struct DebugShell {
    connection: ProbeConnection,
    claim_code: String,
    auth: Option<AuthGrant>,
    disk_id: Option<String>,
    session: Option<ProbeSession>,
    metadata: Option<SessionMetadata>,
}

impl DebugShell {
    fn new(connection: ProbeConnection, claim_code: String) -> Self {
        Self {
            connection,
            claim_code,
            auth: None,
            disk_id: None,
            session: None,
            metadata: None,
        }
    }

    fn run_loop(&mut self) -> Result<(), String> {
        let stdin = io::stdin();

        loop {
            print!("> ");
            io::stdout()
                .flush()
                .map_err(|error| format!("stdout-flush-failed: {}", error))?;

            let mut line = String::new();
            let read = stdin
                .read_line(&mut line)
                .map_err(|error| format!("stdin-read-failed: {}", error))?;
            if read == 0 {
                self.shutdown();
                println!("state=eof");
                return Ok(());
            }

            let tokens = line.split_whitespace().collect::<Vec<_>>();
            if tokens.is_empty() {
                continue;
            }

            match tokens[0].to_ascii_lowercase().as_str() {
                "help" => self.print_help(),
                "state" => self.print_state(),
                "auth" => {
                    if let Err(error) = self.auth() {
                        eprintln!("error: {}", error);
                    }
                }
                "open" => {
                    if let Err(error) = self.open() {
                        eprintln!("error: {}", error);
                    }
                }
                "close" => {
                    if let Err(error) = self.close_session() {
                        eprintln!("error: {}", error);
                    }
                }
                "exit" | "quit" => {
                    self.shutdown();
                    return Ok(());
                }
                other => println!("unknown command: {}", other),
            }
        }
    }

    fn auth(&mut self) -> Result<(), String> {
        let auth = self
            .connection
            .authenticate(&self.claim_code)
            .map_err(|error| error.to_string())?;
        println!(
            "auth_ok disk_id={} auth_id={}",
            auth.disk_id(),
            auth.auth_id()
        );
        self.disk_id = Some(auth.disk_id().to_string());
        self.auth = Some(auth);
        Ok(())
    }

    fn open(&mut self) -> Result<(), String> {
        let Some(auth) = self.auth.clone() else {
            return Err("auth-required".to_string());
        };
        if self.session.is_some() {
            return Err("session-already-open".to_string());
        }

        let session = self
            .connection
            .open_session(&auth)
            .map_err(|error| error.to_string())?;
        let versions = CompactSession::new(false, true).advertised_versions();
        if let Err(error) = self.connection.renegotiate_compact(&session, &versions) {
            let _ = self
                .connection
                .close_session(&session, SessionCloseReason::NormalClose);
            return Err(error.to_string());
        }
        if let Err(error) = self.connection.resume(&session) {
            let _ = self
                .connection
                .close_session(&session, SessionCloseReason::NormalClose);
            return Err(error.to_string());
        }
        let metadata = match self.connection.describe(&session) {
            Ok(metadata) => metadata,
            Err(error) => {
                let _ = self
                    .connection
                    .close_session(&session, SessionCloseReason::NormalClose);
                return Err(error.to_string());
            }
        };
        println!(
            "open_ok disk_id={} session_id={} disk_bytes={} read_only={} raw_limit_bytes={}",
            auth.disk_id(),
            session.session_id(),
            metadata.disk_size_bytes,
            metadata.read_only,
            MAX_DATA_PLANE_RAW_BYTES
        );
        self.disk_id = Some(auth.disk_id().to_string());
        self.auth = None;
        self.metadata = Some(metadata);
        self.session = Some(session);
        Ok(())
    }

    fn close_session(&mut self) -> Result<(), String> {
        let Some(session) = self.session.as_ref() else {
            println!("close_skip no-session");
            return Ok(());
        };

        let session_id = session.session_id();
        self.connection
            .close_session(session, SessionCloseReason::NormalClose)
            .map_err(|error| error.to_string())?;
        self.session = None;
        self.metadata = None;
        println!("closed session_id={}", session_id);
        Ok(())
    }

    fn print_state(&self) {
        let disk_id = self
            .auth
            .as_ref()
            .map(|auth| auth.disk_id().to_string())
            .or_else(|| self.disk_id.clone())
            .unwrap_or_else(|| "-".to_string());
        let connected = self.connection.is_connected();
        let phase = self.connection.phase_name();
        let snapshot = self.connection.connection_diagnostic_snapshot();

        match &self.session {
            Some(session) => {
                println!(
                    "state connected={} phase={} disk_id={} session=open({}) connection_closed={} active_session_count={}",
                    bool_to_text(connected),
                    phase,
                    disk_id,
                    session.session_id(),
                    bool_to_text(snapshot.lifecycle_closed),
                    snapshot.active_session_count
                );
            }
            None => {
                println!(
                    "state connected={} phase={} disk_id={} session=none",
                    bool_to_text(connected),
                    phase,
                    disk_id
                );
            }
        }
    }

    fn print_help(&self) {
        println!("commands:");
        println!("  help   show this help");
        println!("  state  print connection/auth/session state");
        println!("  auth   run AuthStart/AuthFinish on current connection");
        println!(
            "  open   run SessionOpen/CompactRenegotiate/SessionResume/SessionDescribe using current auth grant"
        );
        println!("  close  run Close for current session");
        println!("  exit   close session/connection and quit");
    }

    fn shutdown(&mut self) {
        if let Some(session) = self.session.take() {
            let _ = self
                .connection
                .close_session(&session, SessionCloseReason::NormalClose);
        }
        self.connection.close_connection();
    }
}

fn bool_to_text(value: bool) -> &'static str {
    if value { "yes" } else { "no" }
}

#[cfg(test)]
mod tests {
    use super::parse_args;

    fn args(values: &[&str]) -> Vec<String> {
        values.iter().map(|value| value.to_string()).collect()
    }

    #[test]
    fn net_only_requires_server_url_and_claim_code() {
        assert_eq!(
            parse_args(&args(&["rust-cli_net-only"])).expect_err("missing arguments"),
            "usage: rust-cli_net-only <server_url> <claim_code>"
        );
        assert_eq!(
            parse_args(&args(&["rust-cli_net-only", "zydn://127.0.0.1:9736"]))
                .expect_err("missing claim code"),
            "usage: rust-cli_net-only <server_url> <claim_code>"
        );
    }

    #[test]
    fn net_only_parses_startup_arguments_without_driver_state() {
        let (server_url, claim_code) = parse_args(&args(&[
            "rust-cli_net-only",
            "zydn://127.0.0.1:9736",
            "claim-code",
        ]))
        .expect("valid arguments");
        assert_eq!(server_url.as_str(), "zydn://127.0.0.1:9736");
        assert_eq!(claim_code, "claim-code");
    }
}
