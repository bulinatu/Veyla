//! Native progress surface for the small online/offline bootstrap.
//!
//! The full installer is a GPUI application. The bootstrap deliberately stays
//! tiny, so it uses a Windows task dialog with a progress bar instead of
//! linking the whole UI toolkit. The process is built as a GUI-subsystem
//! executable: a double-click never opens a console window.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;

use windows_sys::Win32::Foundation::{HWND, LPARAM, WPARAM};
use windows_sys::Win32::UI::Controls::{
    InitCommonControlsEx, TaskDialogIndirect, ICC_STANDARD_CLASSES, INITCOMMONCONTROLSEX,
    TASKDIALOGCONFIG, TDCBF_CANCEL_BUTTON, TDE_CONTENT, TDE_MAIN_INSTRUCTION,
    TDF_ALLOW_DIALOG_CANCELLATION, TDF_SHOW_PROGRESS_BAR, TDM_SET_ELEMENT_TEXT,
    TDM_SET_PROGRESS_BAR_POS, TDN_BUTTON_CLICKED, TDN_CREATED, TDN_TIMER,
};
use windows_sys::Win32::UI::WindowsAndMessaging::{
    KillTimer, MessageBoxW, PostMessageW, SendMessageW, SetTimer, IDCANCEL, MB_ICONERROR, MB_OK,
    WM_CLOSE,
};

#[derive(Default)]
struct State {
    phase: String,
    detail: String,
    fraction: f32,
    done: bool,
    error: Option<String>,
    canceled: bool,
}

/// Handle passed to the worker. It is cheap to clone and safe to use from the
/// download/verification thread.
#[derive(Clone)]
pub struct Progress {
    state: Arc<Mutex<State>>,
}

impl Progress {
    pub fn set(&self, phase: &str, fraction: f32, detail: &str) {
        if let Ok(mut state) = self.state.lock() {
            state.phase = phase.to_string();
            state.detail = detail.to_string();
            state.fraction = fraction.clamp(0.0, 1.0);
        }
    }

    pub fn detail(&self, detail: &str) {
        if let Ok(mut state) = self.state.lock() {
            state.detail = detail.to_string();
        }
    }

    pub fn canceled(&self) -> bool {
        self.state
            .lock()
            .map(|state| state.canceled)
            .unwrap_or(false)
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Outcome {
    Completed,
    Canceled,
}

struct DialogContext {
    state: Arc<Mutex<State>>,
    created: AtomicBool,
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

unsafe extern "system" fn callback(
    hwnd: HWND,
    msg: u32,
    wparam: WPARAM,
    _lparam: LPARAM,
    data: isize,
) -> i32 {
    let context = unsafe { &*(data as *const DialogContext) };
    match msg as i32 {
        TDN_CREATED => {
            context.created.store(true, Ordering::SeqCst);
            unsafe {
                SetTimer(hwnd, 1, 100, None);
            }
            0
        }
        TDN_TIMER => {
            let (phase, detail, fraction, done) = {
                let state = context.state.lock().unwrap();
                (
                    state.phase.clone(),
                    state.detail.clone(),
                    state.fraction,
                    state.done,
                )
            };
            let position = (fraction.clamp(0.0, 1.0) * 100.0).round() as usize;
            unsafe {
                SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_POS as u32, position, 0);
            }
            let phase_wide = wide(&phase);
            let detail_wide = wide(&detail);
            unsafe {
                SendMessageW(
                    hwnd,
                    TDM_SET_ELEMENT_TEXT as u32,
                    TDE_MAIN_INSTRUCTION as usize,
                    phase_wide.as_ptr() as isize,
                );
                SendMessageW(
                    hwnd,
                    TDM_SET_ELEMENT_TEXT as u32,
                    TDE_CONTENT as usize,
                    detail_wide.as_ptr() as isize,
                );
            }
            if done {
                unsafe {
                    KillTimer(hwnd, 1);
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
            0
        }
        TDN_BUTTON_CLICKED => {
            if wparam as i32 == IDCANCEL {
                if let Ok(mut state) = context.state.lock() {
                    state.canceled = true;
                }
            }
            0
        }
        _ => 0,
    }
}

unsafe fn show_dialog(
    title: &str,
    phase: &str,
    detail: &str,
    context: &DialogContext,
) -> Result<i32, String> {
    let mut controls = INITCOMMONCONTROLSEX {
        dwSize: std::mem::size_of::<INITCOMMONCONTROLSEX>() as u32,
        dwICC: ICC_STANDARD_CLASSES,
    };
    unsafe {
        InitCommonControlsEx(&mut controls);
    }
    let title = wide(title);
    let phase = wide(phase);
    let detail = wide(detail);
    let mut config = TASKDIALOGCONFIG::default();
    config.cbSize = std::mem::size_of::<TASKDIALOGCONFIG>() as u32;
    config.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_ALLOW_DIALOG_CANCELLATION;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = title.as_ptr();
    config.pszMainInstruction = phase.as_ptr();
    config.pszContent = detail.as_ptr();
    config.pfCallback = Some(callback);
    config.lpCallbackData = context as *const DialogContext as isize;
    config.cxWidth = 460;
    let mut button = 0i32;
    let hr = unsafe {
        TaskDialogIndirect(
            &config,
            &mut button,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
        )
    };
    if hr < 0 {
        return Err(format!(
            "Cannot show the Veyla setup window (HRESULT 0x{hr:08X})."
        ));
    }
    Ok(button)
}

/// Runs `work` on a worker thread and shows a native progress dialog on the
/// calling thread. The dialog closes automatically when the worker completes.
/// Cancellation is cooperative: the worker must poll `Progress::canceled`.
pub fn run<F>(
    title: &str,
    phase: &str,
    detail: &str,
    work: F,
) -> Result<Outcome, String>
where
    F: FnOnce(Progress) -> Result<(), String> + Send + 'static,
{
    let state = Arc::new(Mutex::new(State {
        phase: phase.to_string(),
        detail: detail.to_string(),
        ..State::default()
    }));
    let context = Box::new(DialogContext {
        state: state.clone(),
        created: AtomicBool::new(false),
    });
    let worker_state = state.clone();
    let worker = thread::spawn(move || {
        let result = work(Progress {
            state: worker_state.clone(),
        });
        if let Ok(mut state) = worker_state.lock() {
            state.done = true;
            state.fraction = 1.0;
            if let Err(error) = result {
                state.error = Some(error);
            }
        }
    });
    let button = unsafe { show_dialog(title, phase, detail, &context) }?;
    let canceled = state
        .lock()
        .map(|state| state.canceled || (!state.done && button == IDCANCEL))
        .unwrap_or(false);
    if canceled {
        if let Ok(mut state) = state.lock() {
            state.canceled = true;
        }
    }
    let _ = worker.join();
    if canceled {
        return Ok(Outcome::Canceled);
    }
    if let Some(error) = state.lock().ok().and_then(|state| state.error.clone()) {
        return Err(error);
    }
    Ok(Outcome::Completed)
}

/// A native, non-console error surface for the bootstrap.
pub fn error_box(message: &str) {
    let title = wide("Veyla Setup");
    let body = wide(message);
    unsafe {
        MessageBoxW(
            std::ptr::null_mut(),
            body.as_ptr(),
            title.as_ptr(),
            MB_OK | MB_ICONERROR,
        );
    }
}
