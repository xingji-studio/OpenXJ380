# SPDX-License-Identifier: Apache-2.0
"""Regenerate fixtures/wifi_wpa2.txt using Python hashlib and cryptography."""
import hashlib
import hmac
from struct import pack

from cryptography.hazmat.primitives.ciphers.aead import AESCCM
from cryptography.hazmat.primitives.keywrap import aes_key_wrap


def main():
    sta = bytes.fromhex("021122334455")
    ap = bytes.fromhex("023031323334")
    peer = bytes.fromhex("02eeff001122")
    broadcast = bytes.fromhex("ffffffffffff")
    snonce, anonce = bytes(range(32)), bytes(range(32, 64))
    pmk = hashlib.pbkdf2_hmac("sha1", b"password", b"IEEE", 4096, 32)
    material = b"".join(sorted([sta, ap]) + sorted([snonce, anonce]))
    ptk = b"".join(hmac.digest(pmk, b"Pairwise key expansion\0" + material + bytes([i]), "sha1")
                   for i in range(3))
    kck, kek, tk = ptk[:16], ptk[16:32], ptk[32:48]
    gtk1, gtk2 = bytes(range(64, 80)), bytes(range(80, 96))
    rsc1, rsc2 = 0x020000002a, 0x0300000030
    rsn = bytes.fromhex("30140100000fac040100000fac040100000fac020000")
    ap_rsn = rsn[:-2] + b"\x80\x00"  # PMF capable, optional for this WPA2 station.

    def key_message(flags, replay, key_len=0, nonce=bytes(32), rsc=0, data=b""):
        descriptor = b"\x02" + pack(">HHQ", flags, key_len, replay) + nonce + bytes(16)
        descriptor += pack("<Q", rsc) + bytes(8 + 16) + pack(">H", len(data)) + data
        packet = b"\x02\x03" + pack(">H", len(descriptor)) + descriptor
        if flags & 0x0100:
            mic = hmac.digest(kck, packet, "sha1")[:16]
            packet = packet[:81] + mic + packet[97:]
        return packet

    def key_data(key, index, advertised_rsn=b""):
        data = advertised_rsn + bytes.fromhex("dd16000fac01") + bytes([index, 0]) + key
        if len(data) % 8:
            data += b"\xdd" + bytes((-len(data) - 1) % 8)
        return aes_key_wrap(kek, data)

    def ccmp(header, number, key, index, llc):
        qos = header[24:]
        aad = bytes([header[0] & 0x8f, header[1] & 0xc7]) + header[4:22] + bytes([header[22] & 15, 0]) + qos
        pn = number.to_bytes(6, "little")
        cc_header = pn[:2] + bytes([0, (index << 6) | 0x20]) + pn[2:]
        nonce = (qos[:1] or b"\0") + header[10:16] + pn[::-1]
        return header + cc_header + AESCCM(key, tag_length=8).encrypt(nonce, llc, aad)

    def inbound(to, source, protected=True, qos=b""):
        fc = (0x88 if qos else 0x08, 0x42 if protected else 0x02)
        return bytes(fc) + bytes(2) + to + ap + source + bytes(2) + qos

    snap = bytes.fromhex("aaaa03000000")
    ethertype = bytes.fromhex("0800")
    payload = b"XJ380\0WPA2\xff"
    llc = snap + ethertype + payload
    tx_header = bytes.fromhex("08410000") + ap + sta + peer + bytes(2)
    gtk_before = key_data(gtk1, 1, ap_rsn)
    gtk_after = key_data(gtk2, 2)
    m1 = key_message(0x008a, 10, 16, anonce)
    m3 = key_message(0x13ca, 11, 16, anonce, rsc1, gtk_before)
    group = key_message(0x1382, 13, rsc=rsc2, data=gtk_after)
    print("# Synthetic frames. Regenerate with tests/wifi_wpa2_vectors.py.")
    for name, value in {
        "station": sta, "ap": ap, "nonce": snonce, "pmk": pmk, "ap_rsn": ap_rsn[2:],
        "m1": m1, "m2": key_message(0x010a, 10, nonce=snonce, data=rsn),
        "m3": m3, "m4": key_message(0x030a, 11),
        "m3_retry": key_message(0x13ca, 12, 16, anonce, rsc1, gtk_before),
        "m4_retry": key_message(0x030a, 12),
        "m3_wrong_rsn": key_message(0x13ca, 11, 16, anonce, rsc1, key_data(gtk1, 1, rsn)),
        "group1": group, "group2": key_message(0x0302, 13),
        "group_retry": key_message(0x1382, 14, rsc=rsc2, data=gtk_after),
        "group2_retry": key_message(0x0302, 14),
        "station_ethernet": peer + sta + ethertype + payload,
        "station_first": ccmp(tx_header, 1, tk, 0, llc),
        "station_second": ccmp(tx_header, 2, tk, 0, llc),
        "peer_ethernet": sta + peer + ethertype + payload,
        "peer_plain": inbound(sta, peer, False) + llc,
        "peer_ccmp": ccmp(inbound(sta, peer, qos=b"\x05\0"), 7, tk, 0, llc),
        "peer_other_tid": ccmp(inbound(sta, peer, qos=b"\x06\0"), 7, tk, 0, llc),
        "peer_ccmp_next": ccmp(inbound(sta, peer, qos=b"\x05\0"), 8, tk, 0, llc),
        "broadcast_ethernet": broadcast + peer + ethertype + payload,
        "broadcast_old": ccmp(inbound(broadcast, peer), rsc1, gtk1, 1, llc),
        "broadcast_ccmp": ccmp(inbound(broadcast, peer), rsc1 + 1, gtk1, 1, llc),
        "broadcast_rekey": ccmp(inbound(broadcast, peer), rsc2 + 1, gtk2, 2, llc),
        "broadcast_rekey_next": ccmp(inbound(broadcast, peer), rsc2 + 2, gtk2, 2, llc),
        "ap_eapol1": inbound(sta, ap, False) + snap + b"\x88\x8e" + m1,
        "ap_eapol1_wrong_source": inbound(sta, peer, False) + snap + b"\x88\x8e" + m1,
        "ap_group1": ccmp(inbound(sta, ap), 9, tk, 0, snap + b"\x88\x8e" + group),
    }.items():
        print(name, value.hex())


if __name__ == "__main__":
    main()
