// SPDX-License-Identifier: MIT
//! Samsung call-route transitions, adapted from ASoftware's callaudio.c.
//! This code does not acquire audio services or run until the takeover backend calls it.

use crate::hal::aidl::{self, Connection, Parcel};

/// The subscription and route for a modem-reported call. No caller or subscriber identifiers.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Call {
    slot: u8,
    over_ip: bool,
}

impl Call {
    /// Only validated SIM slots and call states that need a route are accepted. Incoming ring
    /// and call waiting use the guest's ringtone; do not switch audio for those notifications.
    pub fn from_modem(subscription: u8, state: u8, mode: u8) -> Option<Self> {
        (subscription < 2 && matches!(state, 1 | 3..=6 | 10))
            .then_some(Self { slot: subscription + 1, over_ip: matches!(mode, 4 | 7 | 8) })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Command {
    Slot(u8),
    State(i32),
    Mode(i32),
}

/// Unlike the upstream cached flags, an unknown route is never treated as a successful call.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
enum State {
    #[default]
    Off,
    On(Call),
    Unknown,
}

#[derive(Default)]
pub struct Route {
    state: State,
}

impl Route {
    /// Run from the session worker, not a modem reader under its lock. On any failure, attempt
    /// both teardown operations and never cache a failed command as applied. A later teardown
    /// retries if Android's state could not be confirmed.
    pub fn update<E>(&mut self, next: Option<Call>, mut send: impl FnMut(Command) -> Result<(), E>) -> Result<(), E> {
        if next.is_none() || self.state == State::Unknown {
            self.clear(&mut send)?;
        }
        let Some(call) = next else { return Ok(()) };
        let last = match self.state {
            State::On(last) => Some(last),
            _ => None,
        };
        let result = (|| {
            if !last.is_some_and(|old| old.slot == call.slot) {
                send(Command::Slot(call.slot))?;
            }
            if !last.is_some_and(|old| old.over_ip == call.over_ip) {
                send(Command::State(if call.over_ip { 514 } else { 2 }))?;
            }
            if last.is_none() {
                send(Command::Mode(2))?;
            }
            Ok(())
        })();
        match result {
            Ok(()) => self.state = State::On(call),
            Err(_) => {
                self.state = State::Unknown;
                let _ = self.clear(&mut send);
            }
        }
        result
    }

    fn clear<E>(&mut self, send: &mut impl FnMut(Command) -> Result<(), E>) -> Result<(), E> {
        if self.state == State::Off {
            return Ok(());
        }
        let state = send(Command::State(1));
        let mode = send(Command::Mode(0));
        match state.and(mode) {
            Ok(()) => {
                self.state = State::Off;
                Ok(())
            }
            Err(error) => {
                self.state = State::Unknown;
                Err(error)
            }
        }
    }
}

/// The two audioserver operations observed on the S25 Ultra's tested Android 17 build.
/// Callers must gate this on the device/firmware and exclusive radio ownership.
pub fn send_to_samsung(connection: &Connection, command: Command) -> Result<(), aidl::CallError> {
    let (service, code, request) = match command {
        Command::Slot(slot @ 1..=2) => flinger(&format!("g_call_sim_slot=0x{slot:02x}")),
        Command::State(state @ (1 | 2 | 514)) => flinger(&format!("g_call_state={state}")),
        Command::Mode(mode @ (0 | 2)) => {
            let mut p = Parcel::with_token("android.media.IAudioPolicyService");
            p.put_i32(mode);
            p.put_i32(0); // session audio owner, not an iOS application UID
            ("media.audio_policy", 5, p)
        }
        _ => return Err((-libc::EINVAL).into()),
    };
    let mut get = Parcel::with_token("android.os.IServiceManager");
    get.put_str(service);
    let handle = connection.call(0, 1, &get, |r| aidl::take_handle(connection, r))?;
    let result = connection.call_void(handle, code, &request);
    connection.release(handle);
    result
}

fn flinger(value: &str) -> (&'static str, u32, Parcel) {
    let mut p = Parcel::with_token("android.media.IAudioFlingerService");
    p.put_i32(0); // AUDIO_IO_HANDLE_NONE: global parameters
    p.put_str(value);
    ("media.audio_flinger", 18, p)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ignores_ring_waiting_and_unknown_subscription() {
        for state in [0, 2, 7, 8, 9, 255] {
            assert_eq!(Call::from_modem(0, state, 4), None);
        }
        assert_eq!(Call::from_modem(2, 3, 4), None);
    }

    #[test]
    fn routes_once_and_returns_to_normal() {
        let mut r = Route::default();
        let mut seen = Vec::new();
        let mut send = |c| {
            seen.push(c);
            Ok::<_, ()>(())
        };
        r.update(Call::from_modem(1, 1, 4), &mut send).unwrap();
        r.update(Call::from_modem(1, 3, 4), &mut send).unwrap();
        r.update(Call::from_modem(0, 3, 3), &mut send).unwrap();
        r.update(None, &mut send).unwrap();
        r.update(None, &mut send).unwrap();
        assert_eq!(
            seen,
            [
                Command::Slot(2),
                Command::State(514),
                Command::Mode(2),
                Command::Slot(1),
                Command::State(2),
                Command::State(1),
                Command::Mode(0)
            ]
        );
    }

    #[test]
    fn failed_transition_attempts_both_rollbacks_and_retries() {
        let mut r = Route::default();
        let mut seen = Vec::new();
        let result = r.update(Call::from_modem(0, 3, 4), |command| {
            seen.push(command);
            if matches!(command, Command::Mode(2) | Command::State(1)) {
                Err("fail")
            } else {
                Ok(())
            }
        });
        assert_eq!(result, Err("fail"));
        assert_eq!(r.state, State::Unknown);
        r.update(None, |command| {
            seen.push(command);
            Ok::<_, ()>(())
        })
        .unwrap();
        assert_eq!(
            seen,
            [
                Command::Slot(1),
                Command::State(514),
                Command::Mode(2),
                Command::State(1),
                Command::Mode(0),
                Command::State(1),
                Command::Mode(0)
            ]
        );
        assert_eq!(r.state, State::Off);
    }
}
