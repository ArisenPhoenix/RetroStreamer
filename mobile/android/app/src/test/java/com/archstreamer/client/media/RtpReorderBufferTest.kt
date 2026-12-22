package com.archstreamer.client.media

import org.junit.Assert.assertEquals
import org.junit.Test

class RtpReorderBufferTest {
    private fun rtp(seq: Int, ssrc: Int): ByteArray {
        val packet = ByteArray(16)
        packet[0] = 0x80.toByte()
        packet[1] = 96
        packet[2] = (seq shr 8).toByte()
        packet[3] = seq.toByte()
        packet[8] = (ssrc ushr 24).toByte()
        packet[9] = (ssrc ushr 16).toByte()
        packet[10] = (ssrc ushr 8).toByte()
        packet[11] = ssrc.toByte()
        return packet
    }

    private fun RtpVideoPlayer.RtpReorderBuffer.feed(seqs: IntRange, ssrc: Int, out: MutableList<Int>) {
        for (seq in seqs) {
            push(rtp(seq, ssrc), 16) { data, _ ->
                out += ((data[2].toInt() and 0xff) shl 8) or (data[3].toInt() and 0xff)
            }
        }
    }

    @Test
    fun `in-order packets pass straight through`() {
        val buffer = RtpVideoPlayer.RtpReorderBuffer(8)
        val out = mutableListOf<Int>()
        buffer.feed(100..104, ssrc = 1, out)
        assertEquals((100..104).toList(), out)
    }

    @Test
    fun `a restarted encoder numbered behind the old stream is not dropped`() {
        val buffer = RtpVideoPlayer.RtpReorderBuffer(8)
        val out = mutableListOf<Int>()
        buffer.feed(40_000..40_010, ssrc = 1, out)
        out.clear()

        buffer.feed(9_000..9_004, ssrc = 2, out)

        assertEquals((9_000..9_004).toList(), out)
        assertEquals(1, buffer.streamRestarts)
    }

    @Test
    fun `a long jump back on the same stream is taken as a restart too`() {
        val buffer = RtpVideoPlayer.RtpReorderBuffer(8)
        val out = mutableListOf<Int>()
        buffer.feed(40_000..40_010, ssrc = 1, out)
        out.clear()

        buffer.feed(20_000..20_002, ssrc = 1, out)

        assertEquals((20_000..20_002).toList(), out)
    }

    @Test
    fun `a packet a few behind is still a late duplicate`() {
        val buffer = RtpVideoPlayer.RtpReorderBuffer(8)
        val out = mutableListOf<Int>()
        buffer.feed(500..510, ssrc = 1, out)
        out.clear()

        buffer.feed(505..505, ssrc = 1, out)

        assertEquals(emptyList<Int>(), out)
        assertEquals(0, buffer.streamRestarts)
    }
}
