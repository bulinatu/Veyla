//! Minimal HTTPS client for the Veyla online bootstrapper.
//!
//! WinHTTP is used instead of adding an HTTP/TLS crate: it is the Windows
//! trust store, supports system proxies, and keeps the bootstrapper small.

use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
use std::path::Path;
use std::ptr;

use windows_sys::Win32::Foundation::{GetLastError, ERROR_SUCCESS};
use windows_sys::Win32::Networking::WinHttp::{
    WinHttpCloseHandle, WinHttpConnect, WinHttpOpen, WinHttpOpenRequest,
    WinHttpQueryDataAvailable, WinHttpQueryHeaders, WinHttpReadData,
    WinHttpReceiveResponse, WinHttpSendRequest, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
    WINHTTP_FLAG_SECURE, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_QUERY_FLAG_NUMBER,
    WINHTTP_QUERY_STATUS_CODE,
};

type Handle = *mut core::ffi::c_void;

struct WinHandle(Handle);

impl Drop for WinHandle {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe {
                WinHttpCloseHandle(self.0);
            }
        }
    }
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

fn last_error(context: &str) -> String {
    let code = unsafe { GetLastError() };
    format!("{context} (WinHTTP error {code})")
}

struct Url {
    host: String,
    port: u16,
    path: String,
    secure: bool,
}

fn parse_url(url: &str) -> Result<Url, String> {
    let (secure, rest) = if let Some(rest) = url.strip_prefix("https://") {
        (true, rest)
    } else if let Some(rest) = url.strip_prefix("http://") {
        (false, rest)
    } else {
        return Err("Only http:// and https:// URLs are supported.".into());
    };
    let (authority, path) = match rest.split_once('/') {
        Some((authority, path)) => (authority, format!("/{path}")),
        None => (rest, "/".to_string()),
    };
    let (host, port) = match authority.rsplit_once(':') {
        Some((host, port)) if !host.is_empty() && port.chars().all(|c| c.is_ascii_digit()) => {
            let parsed = port
                .parse::<u16>()
                .map_err(|_| "The download URL has an invalid port.".to_string())?;
            (host.to_string(), parsed)
        }
        _ => (
            authority.to_string(),
            if secure { 443 } else { 80 },
        ),
    };
    if host.is_empty() {
        return Err("The download URL has no host.".into());
    }
    Ok(Url {
        host,
        port,
        path,
        secure,
    })
}

fn open_request(url: &str, extra_headers: Option<&str>) -> Result<(WinHandle, WinHandle), String> {
    let parsed = parse_url(url)?;
    let agent = wide("Veyla-Online-Setup/1");
    let session = unsafe {
        WinHttpOpen(
            agent.as_ptr(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            ptr::null(),
            ptr::null(),
            0,
        )
    };
    if session.is_null() {
        return Err(last_error("Cannot open an HTTPS session"));
    }
    let session = WinHandle(session);
    let host = wide(&parsed.host);
    let connect = unsafe { WinHttpConnect(session.0, host.as_ptr(), parsed.port, 0) };
    if connect.is_null() {
        return Err(last_error("Cannot connect to the release host"));
    }
    let connect = WinHandle(connect);
    let verb = wide("GET");
    let object = wide(&parsed.path);
    let request = unsafe {
        WinHttpOpenRequest(
            connect.0,
            verb.as_ptr(),
            object.as_ptr(),
            ptr::null(),
            ptr::null(),
            ptr::null(),
            if parsed.secure { WINHTTP_FLAG_SECURE } else { 0 },
        )
    };
    if request.is_null() {
        return Err(last_error("Cannot create the download request"));
    }
    let request = WinHandle(request);
    let headers = extra_headers.map(wide);
    let sent = unsafe {
        WinHttpSendRequest(
            request.0,
            headers
                .as_ref()
                .map(|h| h.as_ptr())
                .unwrap_or(ptr::null()),
            headers
                .as_ref()
                .map(|h| (h.len() - 1) as u32)
                .unwrap_or(0),
            ptr::null(),
            0,
            0,
            0,
        )
    };
    if sent == 0 {
        return Err(last_error("Cannot send the download request"));
    }
    if unsafe { WinHttpReceiveResponse(request.0, ptr::null_mut()) } == 0 {
        return Err(last_error("No response from the release host"));
    }
    Ok((session, request))
}

fn query_u32(request: Handle, query: u32) -> Option<u32> {
    let mut value = 0u32;
    let mut length = std::mem::size_of::<u32>() as u32;
    let ok = unsafe {
        WinHttpQueryHeaders(
            request,
            query | WINHTTP_QUERY_FLAG_NUMBER,
            ptr::null(),
            (&mut value as *mut u32).cast(),
            &mut length,
            ptr::null_mut(),
        )
    };
    if ok != 0 {
        Some(value)
    } else {
        None
    }
}

pub fn get(url: &str) -> Result<Vec<u8>, String> {
    let (_session, request) = open_request(url, None)?;
    let mut data = Vec::new();
    let mut buffer = vec![0u8; 64 * 1024];
    loop {
        let mut available = 0u32;
        if unsafe { WinHttpQueryDataAvailable(request.0, &mut available) } == 0 {
            return Err(last_error("Cannot query the download size"));
        }
        if available == 0 {
            break;
        }
        let want = available.min(buffer.len() as u32);
        let mut read = 0u32;
        if unsafe {
            WinHttpReadData(
                request.0,
                buffer.as_mut_ptr().cast(),
                want,
                &mut read,
            )
        } == 0
        {
            return Err(last_error("Cannot read the download"));
        }
        if read == 0 {
            break;
        }
        data.extend_from_slice(&buffer[..read as usize]);
    }
    Ok(data)
}

/// Downloads `url` into `dest`, resuming a partial file when the server allows
/// it. The caller must verify the final SHA-256 before executing anything.
pub fn download(url: &str, dest: &Path) -> Result<u64, String> {
    download_with_progress(url, dest, |_, _| true)
}

/// Download with a byte-progress callback. Returning `false` cancels the
/// transfer; the partial file is kept so a later attempt can resume it.
pub fn download_with_progress<F>(url: &str, dest: &Path, mut progress: F) -> Result<u64, String>
where
    F: FnMut(u64, u64) -> bool,
{
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("Cannot create {}: {e}", parent.display()))?;
    }
    let existing = fs::metadata(dest).map(|m| m.len()).unwrap_or(0);
    let range = if existing > 0 {
        Some(format!("Range: bytes={existing}-\r\n"))
    } else {
        None
    };
    let (_session, request) = open_request(url, range.as_deref())?;
    let status = query_u32(request.0, WINHTTP_QUERY_STATUS_CODE).unwrap_or(0);
    let resume = existing > 0 && status == 206;
    let mut offset = if resume { existing } else { 0 };
    let mut file = OpenOptions::new()
        .create(true)
        .write(true)
        .append(resume)
        .truncate(!resume)
        .open(dest)
        .map_err(|e| format!("Cannot write {}: {e}", dest.display()))?;
    let total = query_u32(request.0, WINHTTP_QUERY_CONTENT_LENGTH)
        .map(|n| n as u64 + offset)
        .unwrap_or(0);
    let mut buffer = vec![0u8; 256 * 1024];
    loop {
        let mut available = 0u32;
        if unsafe { WinHttpQueryDataAvailable(request.0, &mut available) } == 0 {
            return Err(last_error("Cannot query the download size"));
        }
        if available == 0 {
            break;
        }
        let want = available.min(buffer.len() as u32);
        let mut read = 0u32;
        if unsafe {
            WinHttpReadData(
                request.0,
                buffer.as_mut_ptr().cast(),
                want,
                &mut read,
            )
        } == 0
        {
            return Err(last_error("Cannot read the download"));
        }
        if read == 0 {
            break;
        }
        file.write_all(&buffer[..read as usize])
            .map_err(|e| format!("Cannot write {}: {e}", dest.display()))?;
        offset += read as u64;
        if !progress(offset, total) {
            return Err("Download canceled.".into());
        }
    }
    if total > 0 && offset != total {
        return Err(format!("Download is incomplete ({offset} of {total} bytes)."));
    }
    file.flush()
        .map_err(|e| format!("Cannot finish {}: {e}", dest.display()))?;
    Ok(offset)
}

#[allow(dead_code)]
fn copy_reader<R: Read>(mut reader: R, dest: &Path) -> Result<u64, String> {
    let mut file = File::create(dest).map_err(|e| format!("Cannot write {}: {e}", dest.display()))?;
    std::io::copy(&mut reader, &mut file).map_err(|e| format!("Cannot copy download: {e}"))
}

#[allow(dead_code)]
fn success_code() -> u32 {
    ERROR_SUCCESS
}
