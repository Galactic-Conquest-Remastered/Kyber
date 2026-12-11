// Shares Maxima's machine-wide registration (background service, Origin ClientPath) with other Maxima installs, such
// as the Kyber launcher's, so starting this CLI does not take them over behind a UAC prompt.
#![cfg(windows)]

use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::time::Duration;

use log::{info, warn};
use maxima::core::background_service::request_library_injection;
use maxima::util::registry::{REG_ARCH_PATH, REG_EAX32_PATH};
use maxima::util::service::{
    is_service_running, is_service_valid, register_service_user, start_service, SERVICE_NAME,
};
use windows_service::service::ServiceAccess;
use windows_service::service_manager::{ServiceManager, ServiceManagerAccess};
use winreg::enums::{HKEY_CLASSES_ROOT, HKEY_LOCAL_MACHINE};
use winreg::RegKey;

const SERVICE_EXE: &str = "maxima-service.exe";
const BOOTSTRAP_EXE: &str = "maxima-bootstrap.exe";
// How long to wait for our service to be registered after the UAC prompt.
const REGISTER_TIMEOUT: Duration = Duration::from_secs(90);

// The executable the registered Maxima background service runs; None when no service is registered.
fn registered_service_exe() -> Option<PathBuf> {
    let manager = ServiceManager::local_computer(None::<&str>, ServiceManagerAccess::CONNECT).ok()?;
    let service = manager.open_service(OsString::from(SERVICE_NAME), ServiceAccess::QUERY_CONFIG).ok()?;
    let path = service.query_config().ok()?.executable_path;
    Some(unquote(&path))
}

// Strips the quotes the service manager may keep around an executable path.
fn unquote(path: &Path) -> PathBuf {
    let text = path.to_string_lossy();
    PathBuf::from(text.trim_matches('"'))
}

// True when the path is an existing file with this file name (case-insensitive).
fn is_named_file(path: &Path, name: &str) -> bool {
    path.is_file() && path.file_name().is_some_and(|file| file.to_string_lossy().eq_ignore_ascii_case(name))
}

// True when another Maxima install's service is registered and its files exist, so this CLI can use it as is.
fn foreign_service_usable() -> bool {
    let Some(exe) = registered_service_exe() else {
        return false;
    };
    let usable = is_named_file(&exe, SERVICE_EXE) && is_named_file(&exe.with_file_name(BOOTSTRAP_EXE), BOOTSTRAP_EXE);
    if usable {
        info!("Using the Maxima service already registered at {}", exe.display());
    }
    usable
}

// True when the registered service is this CLI's own copy.
fn service_is_ours() -> bool {
    is_service_valid().unwrap_or(false)
}

// True when Origin's ClientPath, the EA Desktop install key and the qrc sign-in link point at an existing Maxima
// bootstrap, which is all Maxima needs from the registry; any install's bootstrap hands sign-in to the running CLI.
pub(crate) fn registry_usable() -> bool {
    let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
    let client_path: Option<String> = hklm
        .open_subkey(format!("{REG_ARCH_PATH}\\Origin"))
        .and_then(|origin| origin.get_value("ClientPath"))
        .ok();
    let Some(client_path) = client_path else {
        return false;
    };
    let installed: Option<String> = hklm.open_subkey(REG_EAX32_PATH).and_then(|key| key.get_value("InstallSuccessful")).ok();
    let qrc = RegKey::predef(HKEY_CLASSES_ROOT).open_subkey("qrc").is_ok();
    let usable = is_named_file(Path::new(&client_path), BOOTSTRAP_EXE) && installed.as_deref() == Some("true") && qrc;
    if usable {
        info!("Using the Maxima registry entries already set for {client_path}");
    }
    usable
}

// Registers this CLI's own service (UAC prompt) and waits until it is registered and running.
async fn register_own_service() -> anyhow::Result<()> {
    info!("Installing service...");
    register_service_user()?;
    let deadline = tokio::time::Instant::now() + REGISTER_TIMEOUT;
    while !service_is_ours() {
        if tokio::time::Instant::now() >= deadline {
            anyhow::bail!("The Maxima service was not registered within {} s", REGISTER_TIMEOUT.as_secs());
        }
        tokio::time::sleep(Duration::from_millis(500)).await;
    }
    if !is_service_running()? {
        start_service().await?;
    }
    Ok(())
}

// Makes a Maxima service available: this CLI's own, or another install's that is registered and present; registers
// ours only when neither is.
pub(crate) async fn ensure_service() -> anyhow::Result<()> {
    if !service_is_ours() && !foreign_service_usable() {
        register_own_service().await?;
    }
    if !is_service_running()? {
        info!("Starting service...");
        start_service().await?;
    }
    Ok(())
}

// Injects through the running service. When another install's service refuses, registers ours and tries once more.
pub(crate) async fn inject(pid: u32, path: &str) -> anyhow::Result<()> {
    match request_library_injection(pid, path).await {
        Ok(()) => Ok(()),
        Err(error) if !service_is_ours() => {
            warn!("Injection through the shared Maxima service failed ({error}); installing this CLI's own service");
            register_own_service().await?;
            Ok(request_library_injection(pid, path).await?)
        }
        Err(error) => Err(error.into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quotes_around_a_service_path_are_removed() {
        assert_eq!(unquote(Path::new("\"C:\\A B\\maxima-service.exe\"")), PathBuf::from("C:\\A B\\maxima-service.exe"));
        assert_eq!(unquote(Path::new("C:\\A\\maxima-service.exe")), PathBuf::from("C:\\A\\maxima-service.exe"));
    }

    #[test]
    fn only_an_existing_file_with_the_name_counts() {
        let dir = std::env::temp_dir().join(format!("kyber-shared-service-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let exe = dir.join("Maxima-Service.EXE");
        std::fs::write(&exe, b"x").unwrap();
        assert!(is_named_file(&exe, SERVICE_EXE));
        assert!(!is_named_file(&exe, BOOTSTRAP_EXE));
        assert!(!is_named_file(&dir.join("missing").join(SERVICE_EXE), SERVICE_EXE));
        let _ = std::fs::remove_dir_all(&dir);
    }
}
