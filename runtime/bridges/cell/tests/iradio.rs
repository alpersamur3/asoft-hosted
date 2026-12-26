// SPDX-License-Identifier: MIT
//! Comprehensive host tests for Samsung S24 Ultra Android Stable AIDL `IRadio*` v2 wire format,
//! privacy guarantees, callback dispatcher, and state transitions.

use onebridges::hal::aidl::{self, Object, Parcel, Reader};
use onecell::client::{
    RadioClientError, RadioDispatcher, RadioDomain, ResponsePayload, OBJ_DATA_IND, OBJ_DATA_RESP, OBJ_MODEM_IND,
    OBJ_MODEM_RESP, OBJ_NET_IND, OBJ_NET_RESP, OBJ_SIM_IND, OBJ_SIM_RESP,
};
use onecell::iradio::*;
use std::sync::Arc;
use std::time::Duration;

fn slot_obj(slot: RadioSlot, base: u64) -> u64 {
    base | ((slot.number() as u64) << 8)
}

#[test]
fn verified_s24u_v2_descriptors_hashes_and_codes() {
    assert_eq!(RADIO_AIDL_VERSION, 2);
    assert_eq!(RADIO_MODEM_HASH, "09927560afccc75a063944fbbab3af48099261ca");
    assert_eq!(RADIO_SIM_HASH, "4f348cc7aca716cc41c09ea95895c4b261231035");
    assert_eq!(RADIO_NETWORK_HASH, "1b6608f238bd0b1c642df315621a7b605eafc883");
    assert_eq!(RADIO_DATA_HASH, "cb458326b02e0e87143f24118543e8cc7d6a9e8e");
    assert_eq!(RADIO_CONFIG_HASH, "0be135cf3de9586d6aab5b8cb6af0ba425431743");
    assert_eq!(RadioSlot::Slot1.instance(RADIO_SIM), "android.hardware.radio.sim.IRadioSim/slot1");
    assert_eq!(RadioSlot::Slot2.instance(RADIO_DATA), "android.hardware.radio.data.IRadioData/slot2");
    assert_eq!(RadioSlot::from_number(1), Some(RadioSlot::Slot1));
    assert_eq!(RadioSlot::from_number(2), Some(RadioSlot::Slot2));
    assert_eq!(RadioSlot::from_number(0), None);
    assert_eq!(RadioSlot::from_number(3), None);
}

#[test]
fn card_status_round_trip_and_privacy_stripping() {
    let fake_iccid = "89012600001234567890";
    let fake_eid = "89049032000001000000000123456789";
    let input = CardStatus {
        card_state: CardState::Present,
        universal_pin_state: PinState::Disabled,
        gsm_umts_app_index: 0,
        cdma_app_index: -1,
        ims_app_index: 1,
        applications: vec![
            AppStatus {
                app_type: AppType::Usim,
                app_state: AppState::Ready,
                perso_substate: 0,
                pin1_replaced: false,
                pin1: PinState::Disabled,
                pin2: PinState::EnabledNotVerified,
            },
            AppStatus {
                app_type: AppType::Isim,
                app_state: AppState::Ready,
                perso_substate: 0,
                pin1_replaced: true,
                pin1: PinState::Disabled,
                pin2: PinState::Disabled,
            },
        ],
        has_iccid: true,
        has_eid: true,
        slot_map: SlotPortMapping { physical_slot_id: 1, port_id: 0 },
        supported_mep_mode: 2,
    };
    let mut p = Parcel::new();
    input.encode_for_test(&mut p, fake_iccid, fake_eid);
    p.put_i32(0x1357_2468);
    let mut r = p.reader();
    let decoded = CardStatus::decode(&mut r).unwrap();
    assert_eq!(decoded, input);
    assert_eq!(r.i32(), 0x1357_2468);
    assert!(decoded.has_iccid);
    assert!(decoded.has_eid);
    assert_eq!(decoded.primary_app().unwrap().app_state, AppState::Ready);

    // Privacy check: neither fake ICCID nor fake EID may exist in debug representation.
    let dbg = format!("{decoded:?}");
    assert!(!dbg.contains(fake_iccid));
    assert!(!dbg.contains(fake_eid));
    assert!(!dbg.contains("890126"));
    assert!(!dbg.contains("890490"));
}

#[test]
fn reg_state_skips_cell_identity_union_variants() {
    // Manually build a RegStateResult parcel with tag=5 (CellIdentityLte) containing sensitive tower IDs.
    let mut p = Parcel::new();
    p.put_parcelable(|p| {
        p.put_i32(RegState::RegHome.to_i32());
        p.put_i32(RadioTech::Nr.to_i32());
        p.put_i32(0); // reasonForDenial
                      // CellIdentity union: non-null (1), tag=5 (CellIdentityLte parcelable)
        p.put_i32(1);
        p.put_i32(5);
        p.put_parcelable(|lte| {
            lte.put_str("310");
            lte.put_str("260");
            lte.put_i32(98765432); // ci (must be skipped!)
            lte.put_i32(421); // pci
            lte.put_i32(55123); // tac
            lte.put_i32(66786); // earfcn
        });
        p.put_str("310260"); // registeredPlmn
                             // AccessTechnologySpecificInfo union: non-null (1), tag=0 (noinit)
        p.put_i32(1);
        p.put_i32(0);
        p.put_i32(1);
    });
    let decoded = RegStateResult::decode(&mut p.reader()).unwrap();
    assert_eq!(decoded.reg_state, RegState::RegHome);
    assert_eq!(decoded.rat, RadioTech::Nr);
    assert_eq!(decoded.registered_plmn, "310260");
    let dbg = format!("{decoded:?}");
    assert!(!dbg.contains("98765432"));
    assert!(!dbg.contains("55123"));

    // Round-trip standard RegStateResult::encode (tag=0 noinit).
    let mut p2 = Parcel::new();
    decoded.encode(&mut p2);
    assert_eq!(RegStateResult::decode(&mut p2.reader()).unwrap(), decoded);
}

#[test]
fn signal_strength_round_trip_and_bars() {
    // 5G NR strong signal (-82 dBm -> 4 bars), LTE secondary (-98 dBm).
    let sig = SignalStrength {
        gsm_rssi: None,
        wcdma_rscp: None,
        lte: LteSignalStrength { rsrp: 98, rsrq: 10, rssnr: 150, ..Default::default() },
        nr: NrSignalStrength { ss_rsrp: 82, ss_rsrq: 8, ss_sinr: 22, ..Default::default() },
    };
    let mut p = Parcel::new();
    sig.encode(&mut p);
    let out = SignalStrength::decode(&mut p.reader()).unwrap();
    assert_eq!(out, sig);
    assert_eq!(out.best_dbm(), Some(-82));
    assert_eq!(out.bars(), 4);

    // LTE-only medium signal (-100 dBm -> 2 bars).
    let lte_only = SignalStrength { lte: LteSignalStrength { rsrp: 100, ..Default::default() }, ..Default::default() };
    assert_eq!(lte_only.best_dbm(), Some(-100));
    assert_eq!(lte_only.bars(), 2);

    // No signal -> 0 bars.
    let none = SignalStrength::default();
    assert_eq!(none.best_dbm(), None);
    assert_eq!(none.bars(), 0);
}

#[test]
fn data_call_setup_result_and_request_parcels() {
    let profile = DataProfileInfo::internet("fast.t-mobile.com");
    let req =
        encode_setup_data_call(42, AccessNetwork::Ngran, &profile, true, DataRequestReason::Normal, &[], &[], 0, true);
    let mut r = req.reader();
    assert!(r.token(RADIO_DATA));
    assert_eq!(r.i32(), 42);
    assert_eq!(r.i32(), AccessNetwork::Ngran as i32);
    let parsed_profile = DataProfileInfo::decode(&mut r).unwrap();
    assert_eq!(parsed_profile, profile);
    assert_eq!(r.i32(), 1); // roamingAllowed
    assert_eq!(r.i32(), DataRequestReason::Normal as i32);
    assert_eq!(r.i32(), 0); // addresses[]
    assert_eq!(r.i32(), 0); // dnses[]
    assert_eq!(r.i32(), 0); // pduSessionId
    assert_eq!(r.i32(), 0); // sliceInfo null
    assert_eq!(r.i32(), 1); // matchAllRuleAllowed
    assert!(!r.is_bad());

    let deact = encode_deactivate_data_call(43, 7, DataRequestReason::Shutdown);
    let mut r = deact.reader();
    assert!(r.token(RADIO_DATA));
    assert_eq!((r.i32(), r.i32(), r.i32()), (43, 7, DataRequestReason::Shutdown as i32));

    let dc = SetupDataCallResult {
        cause: 0,
        suggested_retry_time: -1,
        cid: 7,
        active: DataCallActive::Active,
        protocol: PdpProtocolType::Ipv4v6,
        ifname: "rmnet_data2".into(),
        addresses: vec![LinkAddress {
            address: "10.120.7.33/30".into(),
            properties: 0,
            deprecation_time: -1,
            expiration_time: -1,
        }],
        dnses: vec!["8.8.8.8".into(), "8.8.4.4".into()],
        gateways: vec!["10.120.7.34".into()],
        pcscf: vec![],
        mtu_v4: 1420,
        mtu_v6: 1420,
    };
    let mut p = Parcel::new();
    SetupDataCallResult::encode_list(&mut p, std::slice::from_ref(&dc));
    let decoded = SetupDataCallResult::decode_list(&mut p.reader()).unwrap();
    assert_eq!(decoded, vec![dc]);
}

#[test]
fn set_response_functions_binds_and_detaches_cleanly() {
    let bind = encode_set_response_functions(RADIO_SIM, Some(OBJ_SIM_RESP), Some(OBJ_SIM_IND));
    let mut r = bind.reader();
    assert!(r.token(RADIO_SIM));
    assert_eq!(r.binder(), Object::Local(OBJ_SIM_RESP));
    assert_eq!(r.binder(), Object::Local(OBJ_SIM_IND));
    assert!(!r.is_bad());

    // Shutdown detach: two null binders, zero kernel offsets.
    let detach = encode_set_response_functions(RADIO_SIM, None, None);
    assert!(detach.object_offsets().is_empty());
    let mut r = detach.reader();
    assert!(r.token(RADIO_SIM));
    assert_eq!(r.binder(), Object::Null);
    assert_eq!(r.binder(), Object::Null);
    assert!(!r.is_bad());
}

#[test]
fn dispatcher_full_lifecycle_state_transitions_and_acks() {
    let slot = RadioSlot::Slot1;
    let disp = RadioDispatcher::new(slot);

    // 1. Standard AIDL meta-calls on callback object (`_NTF`, `GET_VERSION`, `GET_HASH`).
    let (reply, ack) =
        disp.dispatch(slot_obj(slot, OBJ_SIM_RESP), aidl::INTERFACE, &mut Parcel::new().reader()).unwrap();
    assert_eq!(ack, None);
    assert_eq!(reply.reader().string(128).as_deref(), Some(RADIO_SIM_RESPONSE));

    let (reply, _) = disp
        .dispatch(slot_obj(slot, OBJ_SIM_RESP), aidl::GET_VERSION, &mut Parcel::with_token(RADIO_SIM_RESPONSE).reader())
        .unwrap();
    let mut r = reply.reader();
    assert_eq!(r.status(), Ok(()));
    assert_eq!(r.i32(), RADIO_AIDL_VERSION);

    let (reply, _) = disp
        .dispatch(slot_obj(slot, OBJ_DATA_IND), aidl::GET_HASH, &mut Parcel::with_token(RADIO_DATA_INDICATION).reader())
        .unwrap();
    let mut r = reply.reader();
    assert_eq!(r.status(), Ok(()));
    assert_eq!(r.string(64).as_deref(), Some(RADIO_DATA_HASH));

    // 2. Unsolicited modem indications: rilConnected + radioStateChanged(ON) with ACK_EXP.
    let mut p = Parcel::with_token(RADIO_MODEM_INDICATION);
    p.put_i32(RadioIndicationType::UnsolicitedAckExp as i32);
    let (_, ack) = disp.dispatch(slot_obj(slot, OBJ_MODEM_IND), MODEM_IND_RIL_CONNECTED, &mut p.reader()).unwrap();
    assert_eq!(ack, Some(RadioDomain::Modem));

    let mut p = Parcel::with_token(RADIO_MODEM_INDICATION);
    p.put_i32(RadioIndicationType::Unsolicited as i32);
    p.put_i32(RadioState::On.to_i32());
    let (_, ack) =
        disp.dispatch(slot_obj(slot, OBJ_MODEM_IND), MODEM_IND_RADIO_STATE_CHANGED, &mut p.reader()).unwrap();
    assert_eq!(ack, None);

    // 3. Solicited baseband, card status (eUICC), operator, data reg, signal strength, setupDataCall.
    let mut p = Parcel::with_token(RADIO_MODEM_RESPONSE);
    RadioResponseInfo { response_type: RadioResponseType::Solicited, serial: 1, error: 0 }.encode(&mut p);
    p.put_str("S928BXXS6EZJ1");
    disp.dispatch(slot_obj(slot, OBJ_MODEM_RESP), MODEM_RESP_GET_BASEBAND_VERSION, &mut p.reader()).unwrap();
    assert_eq!(
        disp.wait_reply(1, Duration::from_millis(50)).unwrap().payload,
        ResponsePayload::BasebandVersion("S928BXXS6EZJ1".into())
    );

    let card = CardStatus {
        card_state: CardState::Present,
        gsm_umts_app_index: 0,
        applications: vec![AppStatus { app_type: AppType::Usim, app_state: AppState::Ready, ..Default::default() }],
        has_iccid: true,
        has_eid: true,
        ..Default::default()
    };
    let mut p = Parcel::with_token(RADIO_SIM_RESPONSE);
    RadioResponseInfo { response_type: RadioResponseType::SolicitedAckExp, serial: 2, error: 0 }.encode(&mut p);
    card.encode_for_test(&mut p, "8901260000999999999", "89049032000000000000000011111111");
    let (_, ack) = disp.dispatch(slot_obj(slot, OBJ_SIM_RESP), SIM_RESP_GET_ICC_CARD_STATUS, &mut p.reader()).unwrap();
    assert_eq!(ack, Some(RadioDomain::Sim));
    assert_eq!(disp.wait_reply(2, Duration::from_millis(50)).unwrap().payload, ResponsePayload::CardStatus(card));

    let mut p = Parcel::with_token(RADIO_NETWORK_RESPONSE);
    RadioResponseInfo { response_type: RadioResponseType::Solicited, serial: 3, error: 0 }.encode(&mut p);
    p.put_str("Example Mobile");
    p.put_str("ExMo");
    p.put_str("310260");
    disp.dispatch(slot_obj(slot, OBJ_NET_RESP), NET_RESP_GET_OPERATOR, &mut p.reader()).unwrap();
    let _ = disp.wait_reply(3, Duration::from_millis(50)).unwrap();

    let reg = RegStateResult {
        reg_state: RegState::RegHome,
        rat: RadioTech::Nr,
        reason_for_denial: 0,
        registered_plmn: "310260".into(),
    };
    let mut p = Parcel::with_token(RADIO_NETWORK_RESPONSE);
    RadioResponseInfo { response_type: RadioResponseType::Solicited, serial: 4, error: 0 }.encode(&mut p);
    reg.encode(&mut p);
    disp.dispatch(slot_obj(slot, OBJ_NET_RESP), NET_RESP_GET_DATA_REG_STATE, &mut p.reader()).unwrap();
    let _ = disp.wait_reply(4, Duration::from_millis(50)).unwrap();

    let sig = SignalStrength { nr: NrSignalStrength { ss_rsrp: 90, ..Default::default() }, ..Default::default() };
    let mut p = Parcel::with_token(RADIO_NETWORK_INDICATION);
    p.put_i32(RadioIndicationType::Unsolicited as i32);
    sig.encode(&mut p);
    disp.dispatch(slot_obj(slot, OBJ_NET_IND), NET_IND_CURRENT_SIGNAL_STRENGTH, &mut p.reader()).unwrap();

    let dc = SetupDataCallResult {
        cause: 0,
        suggested_retry_time: -1,
        cid: 1,
        active: DataCallActive::Active,
        protocol: PdpProtocolType::Ipv4v6,
        ifname: "rmnet_data2".into(),
        addresses: vec![LinkAddress { address: "10.120.7.33/30".into(), ..Default::default() }],
        dnses: vec!["8.8.8.8".into()],
        gateways: vec!["10.120.7.34".into()],
        pcscf: vec![],
        mtu_v4: 1420,
        mtu_v6: 1420,
    };
    let mut p = Parcel::with_token(RADIO_DATA_RESPONSE);
    RadioResponseInfo { response_type: RadioResponseType::Solicited, serial: 5, error: 0 }.encode(&mut p);
    dc.encode(&mut p);
    disp.dispatch(slot_obj(slot, OBJ_DATA_RESP), DATA_RESP_SETUP_DATA_CALL, &mut p.reader()).unwrap();
    let _ = disp.wait_reply(5, Duration::from_millis(50)).unwrap();

    let st = disp.snapshot();
    assert!(st.ril_connected);
    assert_eq!(st.radio_state, RadioState::On);
    let line = st.summary_line();
    assert_eq!(
        line,
        "cell: iradio SIM1: radio on; card present (eUICC), ready; data home, 5G NR (ExMo); \
         signal -90 dBm (3/4 bars); data active cid=1 rmnet_data2 (IPV4V6, 10.120.7.33/30); baseband S928BXXS6EZJ1"
    );
    assert!(!line.contains("890126"));
    assert!(!line.contains("890490"));

    // 4. Unsolicited dataCallListChanged clears calls on deactivation.
    let mut p = Parcel::with_token(RADIO_DATA_INDICATION);
    p.put_i32(RadioIndicationType::Unsolicited as i32);
    SetupDataCallResult::encode_list(&mut p, &[]);
    disp.dispatch(slot_obj(slot, OBJ_DATA_IND), DATA_IND_DATA_CALL_LIST_CHANGED, &mut p.reader()).unwrap();
    assert!(disp.snapshot().data_calls.is_empty());

    // 5. Wrong descriptor token -> BAD_TYPE, unknown object -> UNKNOWN_TRANSACTION.
    assert_eq!(
        disp.dispatch(
            slot_obj(slot, OBJ_SIM_RESP),
            SIM_RESP_GET_ICC_CARD_STATUS,
            &mut Parcel::with_token("wrong.Iface").reader()
        )
        .unwrap_err(),
        aidl::BAD_TYPE
    );
    assert_eq!(disp.dispatch(0xdead_beef, 1, &mut Parcel::new().reader()).unwrap_err(), aidl::UNKNOWN_TRANSACTION);
}

#[test]
fn dispatcher_condvar_wakeup_and_hal_death() {
    let slot = RadioSlot::Slot2;
    let disp = RadioDispatcher::new(slot);
    let bg = Arc::clone(&disp);
    let handle = std::thread::spawn(move || {
        let mut p = Parcel::with_token(RADIO_DATA_RESPONSE);
        RadioResponseInfo { response_type: RadioResponseType::Solicited, serial: 99, error: 0 }.encode(&mut p);
        bg.dispatch(slot_obj(slot, OBJ_DATA_RESP), DATA_RESP_DEACTIVATE_DATA_CALL, &mut p.reader()).unwrap();
    });
    let reply = disp.wait_reply(99, Duration::from_secs(2)).unwrap();
    assert_eq!(reply.payload, ResponsePayload::Void);
    handle.join().unwrap();

    // Death notification wakes waiters with HalDied.
    disp.on_hal_death();
    assert_eq!(disp.wait_reply(100, Duration::from_secs(1)), Err(RadioClientError::HalDied));
}

#[test]
fn malformed_and_truncated_parcels_are_rejected_safely() {
    let empty: &[u8] = &[];
    assert_eq!(RadioResponseInfo::decode(&mut Reader::new(empty, &[])), Err(-libc::EPROTO));
    assert_eq!(CardStatus::decode(&mut Reader::new(empty, &[])), Err(-libc::EPROTO));
    assert_eq!(RegStateResult::decode(&mut Reader::new(empty, &[])), Err(-libc::EPROTO));
    assert_eq!(SignalStrength::decode(&mut Reader::new(empty, &[])), Err(-libc::EPROTO));
    assert_eq!(SetupDataCallResult::decode(&mut Reader::new(empty, &[])), Err(-libc::EPROTO));

    // Huge negative / oversized array count rejected.
    let mut bad = Parcel::new();
    bad.put_i32(10_000);
    assert_eq!(SetupDataCallResult::decode_list(&mut bad.reader()), Err(-libc::EPROTO));
}
