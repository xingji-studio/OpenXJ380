# SPDX-License-Identifier: Apache-2.0
"""Regenerate fixtures/wifi_wpa2.txt using Python hashlib and cryptography."""
import hashlib
import hmac
from struct import pack
from zlib import crc32

from cryptography.hazmat.decrepit.ciphers.algorithms import ARC4
from cryptography.hazmat.primitives.ciphers import Cipher
from cryptography.hazmat.primitives.ciphers.aead import AESCCM
from cryptography.hazmat.primitives.keywrap import aes_key_wrap


AES_SBOX = bytes.fromhex(
    "637c777bf26b6fc53001672bfed7ab76ca82c97dfa5947f0add4a2af9ca472c0"
    "b7fd9326363ff7cc34a5e5f171d8311504c723c31896059a071280e2eb27b275"
    "09832c1a1b6e5aa0523bd6b329e32f8453d100ed20fcb15b6acbbe394a4c58cf"
    "d0efaafb434d338545f9027f503c9fa851a3408f929d38f5bcb6da2110fff3d2"
    "cd0c13ec5f974417c4a77e3d645d197360814fdc222a908846eeb814de5e0bdb"
    "e0323a0a4906245cc2d3ac629195e479e7c8376d8dd54ea96c56f4ea657aae08"
    "ba78252e1ca6b4c6e8dd741f4bbd8b8a703eb5664803f60e613557b986c11d9e"
    "e1f8981169d98e949b1e87e9ce5528df8ca1890dbfe6426841992d0fb054bb16"
)


def tkip_seed(tk, transmitter, tsc):
    def word(data, index=0):
        return int.from_bytes(data[index:index + 2], "little")

    def substitute(value):
        def s(i):
            x = AES_SBOX[i]
            two_x = (x << 1) ^ (0x11b if x & 128 else 0)
            return (two_x, two_x ^ x)

        a, b = s(value & 255)
        c, d = s(value >> 8)
        return ((a ^ d) << 8) | (b ^ c)

    def rotate_right_one(value):
        return (value >> 1) | ((value & 1) << 15)

    tsc0, tsc1, *high = tsc.to_bytes(6, "little")
    p = [word(high), word(high, 2)] + [word(transmitter, i) for i in (0, 2, 4)]
    for rnd in range(8):
        k = (rnd & 1) * 2
        p[0] = (p[0] + substitute(p[4] ^ word(tk, k))) & 0xffff
        p[1] = (p[1] + substitute(p[0] ^ word(tk, k + 4))) & 0xffff
        p[2] = (p[2] + substitute(p[1] ^ word(tk, k + 8))) & 0xffff
        p[3] = (p[3] + substitute(p[2] ^ word(tk, k + 12))) & 0xffff
        p[4] = (p[4] + substitute(p[3] ^ word(tk, k)) + rnd) & 0xffff
    p.append((p[4] + (tsc1 << 8) + tsc0) & 0xffff)
    for i, off in enumerate(range(0, 12, 2)):
        p[i] = (p[i] + substitute(p[i - 1] ^ word(tk, off))) & 0xffff
    p[0] = (p[0] + rotate_right_one(p[5] ^ word(tk, 12))) & 0xffff
    p[1] = (p[1] + rotate_right_one(p[0] ^ word(tk, 14))) & 0xffff
    for i in range(2, 6):
        p[i] = (p[i] + rotate_right_one(p[i - 1])) & 0xffff
    return bytes([tsc1, (tsc1 | 0x20) & 0x7f, tsc0, ((p[5] ^ word(tk)) >> 1) & 255]) + pack("<6H", *p)


def michael(key, message):
    def rol(v, n):
        return ((v << n) | (v >> (32 - n))) & 0xffffffff

    l = int.from_bytes(key[:4], "little")
    r = int.from_bytes(key[4:], "little")
    message += b"\x5a" + bytes(4 + (-len(message) - 1) % 4)
    for off in range(0, len(message), 4):
        l ^= int.from_bytes(message[off:off + 4], "little")
        r ^= rol(l, 17)
        l = (l + r) & 0xffffffff
        b = l.to_bytes(4, "little")
        r ^= int.from_bytes(bytes([b[1], b[0], b[3], b[2]]), "little")
        l = (l + r) & 0xffffffff
        r ^= rol(l, 3)
        l = (l + r) & 0xffffffff
        r ^= rol(l, 30)
        l = (l + r) & 0xffffffff
    return pack("<II", l, r)


def tkip(header, tsc, gtk, index, payload, valid_mic=True):
    seed = tkip_seed(gtk[:16], header[10:16], tsc)
    priority = header[24] & 15 if len(header) > 24 else 0
    pseudo_header = header[4:10] + header[16:22] + bytes([priority, 0, 0, 0])
    mic = michael(gtk[16:24], pseudo_header + payload)
    if not valid_mic:
        mic = mic[:-1] + bytes([mic[-1] ^ 1])
    data = payload + mic
    encrypted = Cipher(ARC4(seed), mode=None).encryptor().update(data + pack("<I", crc32(data)))
    return header + seed[:3] + bytes([index << 6 | 0x20]) + (tsc >> 16).to_bytes(4, "little") + encrypted


def main():
    # IEEE 802.11i key mixing and Michael self-test vectors.
    assert tkip_seed(bytes(range(16)), bytes.fromhex("102233445566"), 0).hex() == "00200033ea8d2f60ca6d1374234a660b"
    assert michael(bytes(8), b"").hex() == "82925c1ca1d130b8"
    sta = bytes.fromhex("021122334455")
    # Both address and nonce ordering must use unsigned octets.
    ap = bytes.fromhex("da3031323334")
    peer = bytes.fromhex("02eeff001122")
    broadcast = bytes.fromhex("ffffffffffff")
    snonce, anonce = bytes(range(0xa0, 0xc0)), bytes(range(32, 64))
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
        data = advertised_rsn + bytes([0xdd, 6 + len(key)]) + bytes.fromhex("000fac01") + bytes([index, 0]) + key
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
    # The router advertises CCMP and TKIP for unicast, TKIP for group, and PSK.
    mixed_ap_rsn = bytes.fromhex("30180100000fac020200000fac04000fac020100000fac020c00")
    mixed_rsn = rsn[:7] + b"\x02" + rsn[8:]
    tkip_gtk = bytes(range(32))
    tkip_next_gtk = bytes((i ^ 128) for i in tkip_gtk)
    tkip_rsc = 0x01234567fefe
    broadcast_header = inbound(broadcast, peer)
    qos_broadcast = inbound(broadcast, peer, qos=b"\x05\x00")
    max_payload = bytes(range(250)) * 6
    mixed_3 = key_data(tkip_gtk, 1, mixed_ap_rsn)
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
        "mixed_ap_rsn": mixed_ap_rsn[2:], "mixed_rsn": mixed_rsn,
        "mixed_m2": key_message(0x010a, 10, nonce=snonce, data=mixed_rsn),
        "mixed_m3": key_message(0x13ca, 11, 16, anonce, tkip_rsc, mixed_3),
        "mixed_m3_retry": key_message(0x13ca, 12, 16, anonce, tkip_rsc, mixed_3),
        "mixed_m3_short_gtk": key_message(0x13ca, 11, 16, anonce, tkip_rsc, key_data(gtk1, 1, mixed_ap_rsn)),
        "mixed_group1": key_message(0x1382, 13, rsc=rsc2, data=key_data(tkip_next_gtk, 2)),
        "mixed_group_retry": key_message(0x1382, 14, 32, rsc=rsc2, data=key_data(tkip_next_gtk, 2)),
        "mixed_michael_replacement": key_message(0x1382, 15, rsc=rsc2,
                                                   data=key_data(tkip_next_gtk[:16] + bytes(16), 2)),
        "tkip_old": tkip(broadcast_header, tkip_rsc, tkip_gtk, 1, llc),
        "tkip_mic_fail": tkip(broadcast_header, tkip_rsc + 1, tkip_gtk, 1, llc, valid_mic=False),
        "tkip_broadcast": tkip(broadcast_header, tkip_rsc + 1, tkip_gtk, 1, llc),
        "tkip_qos": tkip(qos_broadcast, tkip_rsc + 1, tkip_gtk, 1, llc),
        "tkip_qos_max_mtu": tkip(qos_broadcast, tkip_rsc + 2, tkip_gtk, 1, snap + ethertype + max_payload),
        "broadcast_max_mtu": broadcast + peer + ethertype + max_payload,
        "tkip_rekey": tkip(broadcast_header, rsc2 + 1, tkip_next_gtk, 2, llc),
        "tkip_rekey_next": tkip(broadcast_header, rsc2 + 2, tkip_next_gtk, 2, llc),
    }.items():
        print(name, value.hex())


if __name__ == "__main__":
    main()
