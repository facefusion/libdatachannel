/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Registry of the RFC story tests, one file per RFC listed as supported in README.md

#include "../test.hpp"

#include <rtc/rtc.hpp>

#include <vector>

// RFC 8831: WebRTC Data Channels
TestResult test_rfc8831_channel_properties();
TestResult test_rfc8831_message_types();
TestResult test_rfc8831_large_message();
TestResult test_rfc8831_ordered_delivery();
TestResult test_rfc8831_close_channel();
TestResult test_rfc8831_unreliable_lifetime();

// RFC 8834: Media Transport and Use of RTP in WebRTC
#if RTC_ENABLE_MEDIA
TestResult test_rfc8834_rtp_delivery();
TestResult test_rfc8834_sender_report();
TestResult test_rfc8834_receiver_report();
TestResult test_rfc8834_picture_loss_indication();
TestResult test_rfc8834_cname_in_sdp();
#endif

// RFC 7350: DTLS as Transport for STUN
TestResult test_rfc7350_turns_udp_is_not_cleartext();
TestResult test_rfc7350_turns_tcp_is_tls();
TestResult test_rfc7350_default_ports();

// RFC 8261: DTLS Encapsulation of SCTP Packets
#if !defined(_WIN32)
TestResult test_rfc8261_sctp_inside_dtls();
TestResult test_rfc8261_path_mtu();
#endif

// RFC 8445: Interactive Connectivity Establishment (ICE)
TestResult test_rfc8445_candidate_priorities();
TestResult test_rfc8445_credentials();
TestResult test_rfc8445_wrong_password();
TestResult test_rfc8445_selected_pair();
TestResult test_rfc8445_roles_on_the_wire();

// RFC 8489: Session Traversal Utilities for NAT (STUN)
TestResult test_rfc8489_server_reflexive_candidate();
TestResult test_rfc8489_message_format();
TestResult test_rfc8489_default_port();

// RFC 8656: Traversal Using Relays around NAT (TURN)
TestResult test_rfc8656_relay_only();
TestResult test_rfc8656_wrong_credentials();
TestResult test_rfc8656_uri_transports();

// RFC 8835: Transports for WebRTC (IPv6)
TestResult test_rfc8835_ipv6_only();
TestResult test_rfc8835_ipv6_candidate_syntax();

// RFC 8838: Trickle ICE
TestResult test_rfc8838_trickle_support();
TestResult test_rfc8838_trickled_candidates();
TestResult test_rfc8838_end_of_candidates();
TestResult test_rfc8838_half_trickle();
TestResult test_rfc8838_duplicate_candidates();

// RFC 8829: JavaScript Session Establishment Protocol (JSEP)
TestResult test_rfc8829_signaling_states();
TestResult test_rfc8829_rollback();
TestResult test_rfc8829_answer_without_offer();
TestResult test_rfc8829_initial_offer_lines();
TestResult test_rfc8829_relay_policy();
#if RTC_ENABLE_MEDIA
TestResult test_rfc8829_answer_mirrors_offer();
TestResult test_rfc8829_direction();
TestResult test_rfc8829_subsequent_offer();
TestResult test_rfc8829_max_bundle();
TestResult test_rfc8829_rtcp_mux_required();
#endif

// RFC 8841: SDP Offer/Answer for SCTP over DTLS
TestResult test_rfc8841_application_section();
TestResult test_rfc8841_remote_max_message_size();
TestResult test_rfc8841_default_max_message_size();
TestResult test_rfc8841_unlimited_max_message_size();

// RFC 8827: WebRTC Security Architecture
TestResult test_rfc8827_dtls_parameters();
TestResult test_rfc8827_fingerprint_in_sdp();
TestResult test_rfc8827_rsa_and_ecdsa();
TestResult test_rfc8827_wrong_fingerprint();
TestResult test_rfc8827_certificate_from_pem();

// RFC 5764: DTLS-SRTP
#if RTC_ENABLE_MEDIA && !defined(_WIN32)
TestResult test_rfc5764_use_srtp_negotiation();
TestResult test_rfc5764_media_is_encrypted();
TestResult test_rfc5764_tampered_packet_rejected();
TestResult test_rfc5764_replayed_packet_rejected();
TestResult test_rfc5764_srtcp();
TestResult test_rfc5764_demultiplexing();
#endif

// RFC 8837: DSCP Packet Markings for WebRTC QoS
#if RTC_ENABLE_MEDIA && !defined(_WIN32)
TestResult test_rfc8837_markings();
#endif

// RFC 4588: RTP Retransmission Payload Format
#if RTC_ENABLE_MEDIA
TestResult test_rfc4588_sdp();
TestResult test_rfc4588_retransmission_on_the_wire();
#endif

// RFC 8843: BUNDLE
#if RTC_ENABLE_MEDIA
TestResult test_rfc8843_bundle_group();
TestResult test_rfc8843_single_transport();
TestResult test_rfc8843_rtp_demultiplexing();
TestResult test_rfc8843_unique_payload_types();
#endif

// RFC 5761: Multiplexing RTP and RTCP on a Single Port
#if RTC_ENABLE_MEDIA
TestResult test_rfc5761_signaled();
TestResult test_rfc5761_same_port();
TestResult test_rfc5761_payload_type_range();
#endif

// RFC 6455: The WebSocket Protocol
#if RTC_ENABLE_WEBSOCKET && !defined(_WIN32)
TestResult test_rfc6455_opening_handshake();
TestResult test_rfc6455_unsupported_version();
TestResult test_rfc6455_invalid_requests();
TestResult test_rfc6455_subprotocol_selection();
TestResult test_rfc6455_server_frames_unmasked();
TestResult test_rfc6455_unmasked_client_frame();
TestResult test_rfc6455_fragmentation();
TestResult test_rfc6455_invalid_frames();
TestResult test_rfc6455_closing_handshake();
TestResult test_rfc6455_client_request();
TestResult test_rfc6455_client_validates_response();
TestResult test_rfc6455_client_rejects_masked_frames();
#endif

// RFC 2818: HTTP Over TLS
#if RTC_ENABLE_WEBSOCKET
TestResult test_rfc2818_verified_identity();
TestResult test_rfc2818_hostname_mismatch();
TestResult test_rfc2818_untrusted_certificate();
TestResult test_rfc2818_case_insensitive_hostname();
#endif

std::vector<Test> rfc_stories() {
	return {
	    Test("RFC 8831 story: A data channel opened on one side appears on the other with the same properties", test_rfc8831_channel_properties),
	    Test("RFC 8831 story: Text, binary and empty messages keep their type and boundaries", test_rfc8831_message_types),
	    Test("RFC 8831 story: A message larger than the path MTU is fragmented and reassembled", test_rfc8831_large_message),
	    Test("RFC 8831 story: Messages on a reliable ordered channel arrive in order", test_rfc8831_ordered_delivery),
	    Test("RFC 8831 story: Closing a data channel closes it on the remote side only", test_rfc8831_close_channel),
	    Test("RFC 8831 story: A channel with a packet lifetime is announced as partially reliable", test_rfc8831_unreliable_lifetime),
#if RTC_ENABLE_MEDIA
	    Test("RFC 8834 story: RTP packets sent on a track reach the remote track unchanged", test_rfc8834_rtp_delivery),
	    Test("RFC 8834 story: A sender reports with RTCP SR and SDES CNAME in a compound packet", test_rfc8834_sender_report),
	    Test("RFC 8834 story: A receiver reports reception statistics with RTCP RR", test_rfc8834_receiver_report),
	    Test("RFC 8834 story: A receiver can ask the sender for a new keyframe with RTCP PLI", test_rfc8834_picture_loss_indication),
	    Test("RFC 8834 story: Every sent SSRC is signaled with its RTCP CNAME", test_rfc8834_cname_in_sdp),
#endif
	    Test("RFC 7350 story: A turns: server over UDP is never used in the clear", test_rfc7350_turns_udp_is_not_cleartext),
	    Test("RFC 7350 story: A turns: server over TCP uses TLS", test_rfc7350_turns_tcp_is_tls),
	    Test("RFC 7350 story: The secure TURN scheme defaults to port 5349", test_rfc7350_default_ports),
#if !defined(_WIN32)
	    Test("RFC 8261 story: SCTP packets only travel inside DTLS records", test_rfc8261_sctp_inside_dtls),
	    Test("RFC 8261 story: No datagram exceeds the path MTU, large messages are split by SCTP", test_rfc8261_path_mtu),
#endif
	    Test("RFC 8445 story: Candidate priorities follow the type and component rules", test_rfc8445_candidate_priorities),
	    Test("RFC 8445 story: Each peer signals fresh ICE credentials of sufficient length", test_rfc8445_credentials),
	    Test("RFC 8445 story: Checks signed with the wrong password do not establish a connection", test_rfc8445_wrong_password),
	    Test("RFC 8445 story: Both agents agree on the nominated candidate pair", test_rfc8445_selected_pair),
	    Test("RFC 8445 story: Connectivity checks carry the ICE role, priority and credentials", test_rfc8445_roles_on_the_wire),
	    Test("RFC 8489 story: A STUN server tells the peer its reflexive transport address", test_rfc8489_server_reflexive_candidate),
	    Test("RFC 8489 story: Connectivity checks are well-formed STUN messages", test_rfc8489_message_format),
	    Test("RFC 8489 story: A STUN URI without a port uses 3478", test_rfc8489_default_port),
	    Test("RFC 8656 story: Two peers that may only use relays talk through a TURN server", test_rfc8656_relay_only),
	    Test("RFC 8656 story: A TURN server refuses an allocation with wrong credentials", test_rfc8656_wrong_credentials),
	    Test("RFC 8656 story: TURN URIs select the transport to the server", test_rfc8656_uri_transports),
	    Test("RFC 8835 story: Two peers connect over IPv6 only", test_rfc8835_ipv6_only),
	    Test("RFC 8835 story: IPv6 candidates are parsed and serialized", test_rfc8835_ipv6_candidate_syntax),
	    Test("RFC 8838 story: Both peers announce Trickle ICE support", test_rfc8838_trickle_support),
	    Test("RFC 8838 story: Candidates trickled after the description connect the peers", test_rfc8838_trickled_candidates),
	    Test("RFC 8838 story: The end of gathering is signaled", test_rfc8838_end_of_candidates),
	    Test("RFC 8838 story: A peer that does not trickle still connects (half trickle)", test_rfc8838_half_trickle),
	    Test("RFC 8838 story: Receiving the same candidate twice is harmless", test_rfc8838_duplicate_candidates),
	    Test("RFC 8829 story: Offer and answer move both peers through the signaling states", test_rfc8829_signaling_states),
	    Test("RFC 8829 story: A local offer can be rolled back", test_rfc8829_rollback),
	    Test("RFC 8829 story: An answer is refused when no offer is pending", test_rfc8829_answer_without_offer),
	    Test("RFC 8829 story: The initial offer has the mandatory session lines", test_rfc8829_initial_offer_lines),
	    Test("RFC 8829 story: Under the relay policy only relayed candidates are used", test_rfc8829_relay_policy),
#if RTC_ENABLE_MEDIA
	    Test("RFC 8829 story: The answer has the same m= sections in the same order as the offer", test_rfc8829_answer_mirrors_offer),
	    Test("RFC 8829 story: The answer direction complements the offered direction", test_rfc8829_direction),
	    Test("RFC 8829 story: A subsequent offer keeps the session id and increments the version", test_rfc8829_subsequent_offer),
	    Test("RFC 8829 story: With one transport for everything, other m= sections are bundle-only", test_rfc8829_max_bundle),
	    Test("RFC 8829 story: An offer without RTCP multiplexing is rejected under the require policy", test_rfc8829_rtcp_mux_required),
#endif
	    Test("RFC 8841 story: Data channels are described by an SCTP over DTLS m= section", test_rfc8841_application_section),
	    Test("RFC 8841 story: A peer never sends a message larger than the remote maximum", test_rfc8841_remote_max_message_size),
	    Test("RFC 8841 story: Without a=max-message-size the maximum is 64 KiB", test_rfc8841_default_max_message_size),
	    Test("RFC 8841 story: a=max-message-size:0 means messages of any size", test_rfc8841_unlimited_max_message_size),
	    Test("RFC 8827 story: The DTLS handshake uses DTLS 1.2, ECDHE and the mandatory cipher suite", test_rfc8827_dtls_parameters),
	    Test("RFC 8827 story: Each peer advertises a SHA-256 fingerprint of its certificate", test_rfc8827_fingerprint_in_sdp),
	    Test("RFC 8827 story: Peers with RSA and ECDSA certificates interoperate", test_rfc8827_rsa_and_ecdsa),
	    Test("RFC 8827 story: A peer whose certificate does not match the signaled fingerprint is rejected", test_rfc8827_wrong_fingerprint),
	    Test("RFC 8827 story: A peer configured with a PEM certificate advertises its fingerprint", test_rfc8827_certificate_from_pem),
#if RTC_ENABLE_MEDIA && !defined(_WIN32)
	    Test("RFC 5764 story: The DTLS handshake negotiates exactly one SRTP protection profile", test_rfc5764_use_srtp_negotiation),
	    Test("RFC 5764 story: Media is protected with SRTP keyed by the DTLS handshake", test_rfc5764_media_is_encrypted),
	    Test("RFC 5764 story: A tampered SRTP packet is discarded", test_rfc5764_tampered_packet_rejected),
	    Test("RFC 5764 story: A replayed SRTP packet is discarded", test_rfc5764_replayed_packet_rejected),
	    Test("RFC 5764 story: RTCP is protected as SRTCP", test_rfc5764_srtcp),
	    Test("RFC 5764 story: STUN, DTLS and SRTP share one 5-tuple and are demultiplexed", test_rfc5764_demultiplexing),
#endif
#if RTC_ENABLE_MEDIA && !defined(_WIN32)
	    Test("RFC 8837 story: Audio, video and data are marked with DSCPs of one priority level", test_rfc8837_markings),
#endif
#if RTC_ENABLE_MEDIA
	    Test("RFC 4588 story: The retransmission stream is signaled with rtx and apt", test_rfc4588_sdp),
	    Test("RFC 4588 story: A lost packet is retransmitted in a separate RTX stream", test_rfc4588_retransmission_on_the_wire),
#endif
#if RTC_ENABLE_MEDIA
	    Test("RFC 8843 story: Offer and answer bundle every m= section in one group", test_rfc8843_bundle_group),
	    Test("RFC 8843 story: Bundled media and data share a single transport", test_rfc8843_single_transport),
	    Test("RFC 8843 story: RTP packets of bundled tracks are routed by SSRC", test_rfc8843_rtp_demultiplexing),
	    Test("RFC 8843 story: A payload type maps to a single codec across the bundle", test_rfc8843_unique_payload_types),
#endif
#if RTC_ENABLE_MEDIA
	    Test("RFC 5761 story: RTP/RTCP multiplexing is signaled in every RTP m= section", test_rfc5761_signaled),
	    Test("RFC 5761 story: RTP and RTCP share one port and are told apart by payload type", test_rfc5761_same_port),
	    Test("RFC 5761 story: Payload types that collide with RTCP are not used", test_rfc5761_payload_type_range),
#endif
#if RTC_ENABLE_WEBSOCKET && !defined(_WIN32)
	    Test("RFC 6455 story: The server accepts a valid opening handshake", test_rfc6455_opening_handshake),
	    Test("RFC 6455 story: A request for an unsupported version is refused with the supported one", test_rfc6455_unsupported_version),
	    Test("RFC 6455 story: Incomplete or malformed handshakes are refused", test_rfc6455_invalid_requests),
	    Test("RFC 6455 story: The server selects at most one of the requested subprotocols", test_rfc6455_subprotocol_selection),
	    Test("RFC 6455 story: The server never masks its frames", test_rfc6455_server_frames_unmasked),
	    Test("RFC 6455 story: The server fails the connection on an unmasked client frame", test_rfc6455_unmasked_client_frame),
	    Test("RFC 6455 story: A fragmented message is reassembled, with a ping in between", test_rfc6455_fragmentation),
	    Test("RFC 6455 story: Protocol violations in frames fail the connection", test_rfc6455_invalid_frames),
	    Test("RFC 6455 story: The server answers a Close frame and closes the TCP connection", test_rfc6455_closing_handshake),
	    Test("RFC 6455 story: The client sends a valid handshake and masks its frames", test_rfc6455_client_request),
	    Test("RFC 6455 story: The client fails the connection on an invalid server handshake", test_rfc6455_client_validates_response),
	    Test("RFC 6455 story: The client fails the connection on a masked server frame", test_rfc6455_client_rejects_masked_frames),
#endif
#if RTC_ENABLE_WEBSOCKET
	    Test("RFC 2818 story: A client that trusts the server's certificate connects to its hostname", test_rfc2818_verified_identity),
	    Test("RFC 2818 story: A certificate without the IP address is refused for an IP URI", test_rfc2818_hostname_mismatch),
	    Test("RFC 2818 story: A self-signed certificate is refused by default", test_rfc2818_untrusted_certificate),
	    Test("RFC 2818 story: Hostnames match without regard to case", test_rfc2818_case_insensitive_hostname),
#endif
	};
}
