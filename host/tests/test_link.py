"""Потеря кадров: ACK по порядку (UART), NACK платы, DIAG."""

import struct
import time
import unittest

from espdisp import proto
from espdisp.link import BaseLink, SerialLink, UdpLink


def ack_pkt(fid, status):
    return proto.parse(proto.build_raw(proto.ACK, struct.pack("<HBBI", fid, status, 1, 5000), fid))


class AckTest(unittest.TestCase):
    def link(self, cls=SerialLink):
        lk = cls.__new__(cls)
        BaseLink.__init__(lk)
        return lk

    def sent(self, lk, *fids):
        for f in fids:
            lk._mark_sent(f)
            time.sleep(0.001)

    def test_ordered_ack_frees_older(self):
        lk = self.link()
        self.sent(lk, 1, 2, 3)
        lk._handle(ack_pkt(3, proto.ACK_OK))
        self.assertEqual(lk.inflight, {})  # 1 и 2 — потеряны, 3 — получен
        self.assertEqual(lk.cnt["lost_order"], 2)

    def test_dropped_ack_does_not_free_older(self):
        lk = self.link()
        self.sent(lk, 1, 2)
        lk._handle(ack_pkt(2, proto.ACK_DROPPED))  # вытеснен из очереди, мимо показа: кадр 1 ещё рисуется
        self.assertEqual(set(lk.inflight), {1})
        self.assertEqual(lk.cnt["lost_order"], 0)

    def test_udp_not_ordered(self):
        lk = self.link(UdpLink)
        self.sent(lk, 1, 2)
        lk._handle(ack_pkt(2, proto.ACK_OK))
        self.assertEqual(set(lk.inflight), {1})  # по Wi-Fi возможна перестановка

    def test_nack_known_id(self):
        lk = self.link()
        self.sent(lk, 1, 2)
        lk._handle(ack_pkt(1, proto.ACK_RX_ERROR))
        self.assertEqual(set(lk.inflight), {2})
        self.assertEqual(lk.cnt["nack"], 1)

    def test_nack_unknown_id_frees_oldest(self):
        lk = self.link()
        self.sent(lk, 7, 8)
        lk._handle(ack_pkt(proto.ACK_UNKNOWN_ID, proto.ACK_RX_ERROR))
        self.assertEqual(set(lk.inflight), {8})
        self.assertEqual(lk.cnt["nack_unmatched"], 1)

    def test_counters_delta(self):
        lk = self.link()
        self.sent(lk, 1, 2)
        lk._handle(ack_pkt(2, proto.ACK_OK))
        self.assertEqual(lk.take_counters()["lost_order"], 1)
        self.assertEqual(lk.take_counters()["lost_order"], 0)

    def test_expire_counts(self):
        lk = self.link()
        lk.expire_s = 0.01
        lk._lat = None
        lk._alive = True
        lk._mark_sent(1)
        time.sleep(0.03)
        self.assertTrue(lk.wait_window(1))
        self.assertEqual(lk.cnt["expired"], 1)


class DiagTest(unittest.TestCase):
    def test_parse(self):
        body = struct.pack("<10IBBBB", 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, proto.WIFI_STOPPED, 32, 4, 90)
        d = proto.parse_diag(proto.parse(proto.build_raw(proto.DIAG, body)))
        self.assertEqual((d.frames_rx, d.uart_fifo_ovf, d.largest_block, d.wifi_state, d.buf_kb), (1, 3, 10, proto.WIFI_STOPPED, 32))

    def test_wifi_ctl_payload(self):
        p = proto.wifi_set_payload("", flags=proto.WIFI_STOP)
        self.assertEqual(len(p), 99)
        self.assertEqual(p[0], proto.WIFI_STOP)


if __name__ == "__main__":
    unittest.main()
