/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! A peer whose media is there as soon as the DTLS handshake is over.

use std::net::SocketAddr;

use async_trait::async_trait;
use webrtc::api::media_engine::MIME_TYPE_VP8;
use webrtc::media::Sample;
use webrtc::track::track_local::TrackLocal;
use webrtc::util::vnet::interface::Interface;
use webrtc::util::vnet::net::{Net, SocketProvider};
use webrtc::util::{self, Conn};

use super::tests::{command, new_state, receive};
use super::*;
use crate::ipc::ClientMessage;
use crate::socket_provider_tests::describe;

/// The system's sockets, but they send the end of the handshake only together with the first media packet.
struct Sockets {
    interfaces: Vec<Interface>,
    system: Net,
}

struct Socket {
    system: Arc<dyn Conn + Send + Sync>,
    held_back: AsyncMutex<HeldBack>,
}

enum HeldBack {
    Nothing,
    Datagrams(Vec<Vec<u8>>),
    NothingAnymore,
}

#[async_trait]
impl SocketProvider for Sockets {
    fn interfaces(&self) -> Vec<Interface> {
        self.interfaces.clone()
    }

    async fn bind(&self, address: SocketAddr) -> util::Result<Arc<dyn Conn + Send + Sync>> {
        Ok(Arc::new(Socket {
            system: self.system.bind(address).await?,
            held_back: AsyncMutex::new(HeldBack::Nothing),
        }))
    }
}

// What comes first in the datagrams of each protocol: https://www.rfc-editor.org/rfc/rfc7983#section-7
fn ends_handshake(datagram: &[u8]) -> bool {
    const CHANGE_CIPHER_SPEC: u8 = 20;
    datagram[0] == CHANGE_CIPHER_SPEC
}

fn is_media(datagram: &[u8]) -> bool {
    // RTCP looks the same but for its packet types: https://www.rfc-editor.org/rfc/rfc5761#section-4
    matches!(datagram, [128..=191, packet_type, ..] if !(192..=223).contains(packet_type))
}

#[async_trait]
impl Conn for Socket {
    async fn connect(&self, address: SocketAddr) -> util::Result<()> {
        self.system.connect(address).await
    }

    async fn recv(&self, buffer: &mut [u8]) -> util::Result<usize> {
        self.system.recv(buffer).await
    }

    async fn recv_from(&self, buffer: &mut [u8]) -> util::Result<(usize, SocketAddr)> {
        self.system.recv_from(buffer).await
    }

    async fn send(&self, data: &[u8]) -> util::Result<usize> {
        self.system.send(data).await
    }

    async fn send_to(&self, data: &[u8], target: SocketAddr) -> util::Result<usize> {
        let mut held_back = self.held_back.lock().await;
        if matches!(*held_back, HeldBack::Nothing) && ends_handshake(data) {
            *held_back = HeldBack::Datagrams(Vec::new());
        }
        let HeldBack::Datagrams(datagrams) = &mut *held_back else {
            return self.system.send_to(data, target).await;
        };
        datagrams.push(data.to_vec());
        if is_media(data) {
            for datagram in std::mem::take(datagrams) {
                self.system.send_to(&datagram, target).await?;
            }
            *held_back = HeldBack::NothingAnymore;
        }
        Ok(data.len())
    }

    fn local_addr(&self) -> util::Result<SocketAddr> {
        self.system.local_addr()
    }

    fn remote_addr(&self) -> Option<SocketAddr> {
        self.system.remote_addr()
    }

    async fn close(&self) -> util::Result<()> {
        self.system.close().await
    }

    fn as_any(&self) -> &(dyn std::any::Any + Send + Sync) {
        self
    }
}

async fn receive_video_that_comes_with_the_handshake() {
    let system = Net::new(None);
    let interfaces = system.get_interfaces().await;
    let sockets = crate::peer::Sockets::Provider(Arc::new(Sockets { interfaces, system }));
    let remote = build_api(LocalNetwork::Exposed, sockets)
        .unwrap()
        .new_peer_connection(RTCConfiguration::default())
        .await
        .unwrap();
    let codec = RTCRtpCodecCapability {
        mime_type: MIME_TYPE_VP8.to_owned(),
        clock_rate: 90000,
        ..Default::default()
    };
    let track = Arc::new(TrackLocalStaticSample::new(
        codec,
        "video".to_owned(),
        "stream".to_owned(),
    ));
    remote
        .add_track(track.clone() as Arc<dyn TrackLocal + Send + Sync>)
        .await
        .unwrap();
    // webrtc-rs has other rules for a description of one track and nothing else.
    remote.create_data_channel("data", None).await.unwrap();

    let (state, renderer) = new_state(NetworkAccess::Allowed);
    let configuration = r#"{"ice_servers":[],"ice_transport_policy":"all","bundle_policy":"balanced","ice_candidate_pool_size":0,"host_candidates":"exposed"}"#;
    let create = Server::CreatePeerConnection {
        pc_id: 1,
        configuration: configuration.to_owned().into(),
    };
    command(&state, create).await;
    let local = find_pc(&state, 1).await.unwrap();
    let offer = describe(&remote, remote.create_offer(None).await.unwrap()).await;
    assert_eq!(apply_description(&state, 1, "offer", offer.sdp, false).await, None);
    let answer = describe(&local, local.create_answer(None).await.unwrap()).await;
    remote.set_remote_description(answer).await.unwrap();

    let sender = tokio::spawn(async move {
        loop {
            let key_frame = Sample {
                data: vec![0x10; 100].into(),
                duration: Duration::from_millis(5),
                ..Default::default()
            };
            let _ = track.write_sample(&key_frame).await;
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    });

    // More than webrtc-rs reads to find out what a stream is.
    let received = tokio::task::spawn_blocking(move || {
        let mut frame_count = 0;
        while frame_count < 20 {
            match receive(&renderer) {
                Ok(ClientMessage::OnEncodedVideoFrame(_)) => frame_count += 1,
                Ok(ClientMessage::OnTrackEnded(_)) => panic!("the track ended after {frame_count} frames"),
                _ => {}
            }
        }
    });
    let received = tokio::time::timeout(Duration::from_secs(30), received).await;
    // Whatever came of it: a thread that still waits for the service ends with this, and the test only ends after it.
    sender.abort();
    local.close().await.unwrap();
    // NB: Its data channel may fail to say so to an end that is closed.
    let _ = remote.close().await;
    drop(state);
    received.expect("no video reached the renderer").unwrap();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn a_track_lasts_when_its_video_comes_with_the_handshake() {
    // Whether webrtc-rs has opened the stream by the time its first packet is read is up to the threads.
    let connections: Vec<_> = (0..8)
        .map(|_| tokio::spawn(receive_video_that_comes_with_the_handshake()))
        .collect();
    let mut results = Vec::new();
    for connection in connections {
        results.push(connection.await);
    }
    assert!(results.iter().all(Result::is_ok));
}
