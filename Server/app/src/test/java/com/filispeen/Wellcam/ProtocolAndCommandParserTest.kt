package com.filispeen.Wellcam

import com.filispeen.Wellcam.encoder.BitrateSettings
import com.filispeen.Wellcam.encoder.EncoderSupport
import com.filispeen.Wellcam.encoder.VideoCodec
import com.filispeen.Wellcam.transport.CommandParser
import com.filispeen.Wellcam.transport.CommandSet
import com.filispeen.Wellcam.transport.CommandStateRequest
import com.filispeen.Wellcam.transport.Protocol
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class ProtocolAndCommandParserTest {

    @Test
    fun headerEncodesBigEndianFields() {
        val header = Protocol.header(VideoCodec.H265, 1920, 1080, 60, 90)
        assertEquals(Protocol.HEADER_SIZE, header.size)
        val buf = ByteBuffer.wrap(header).order(ByteOrder.BIG_ENDIAN)
        assertEquals('W'.code.toByte(), buf.get())
        assertEquals('C'.code.toByte(), buf.get())
        assertEquals('A'.code.toByte(), buf.get())
        assertEquals('M'.code.toByte(), buf.get())
        assertEquals(Protocol.VERSION.toByte(), buf.get())
        assertEquals(2.toByte(), buf.get())
        assertEquals(1920.toShort(), buf.short)
        assertEquals(1080.toShort(), buf.short)
        assertEquals(60.toShort(), buf.short)
        assertEquals(90.toShort(), buf.short)
    }

    @Test
    fun packetEncodesHeaderAndPayload() {
        val payload = byteArrayOf(1, 2, 3, 4)
        val flags = Protocol.FLAG_KEYFRAME or (2 shl 1)
        val packet = Protocol.packet(Protocol.TYPE_FRAME, flags, 987654321L, payload, 1, 2)
        assertEquals(Protocol.PACKET_HEADER_SIZE + 2, packet.size)
        val buf = ByteBuffer.wrap(packet).order(ByteOrder.BIG_ENDIAN)
        assertEquals(Protocol.TYPE_FRAME.toByte(), buf.get())
        assertEquals(flags.toByte(), buf.get())
        assertEquals(987654321L, buf.long)
        assertEquals(2, buf.int)
        val out = ByteArray(2)
        buf.get(out)
        assertArrayEquals(byteArrayOf(2, 3), out)
    }

    @Test
    fun commandParserHandlesHelloFragmentedAndMultipleCommands() {
        var hellos = 0
        val received = mutableListOf<Pair<Int, String>>()
        val parser = CommandParser(
            onHello = { hellos++ },
            onCommand = { type, payload -> received.add(type to payload) }
        )

        fun buildCmd(type: Int, json: String): ByteArray {
            val body = json.toByteArray(Charsets.UTF_8)
            val buf = ByteBuffer.allocate(7 + body.size).order(ByteOrder.BIG_ENDIAN)
            buf.put("WCMD".toByteArray(Charsets.US_ASCII))
            buf.put(type.toByte())
            buf.putShort(body.size.toShort())
            buf.put(body)
            return buf.array()
        }

        val stream = "HELO".toByteArray(Charsets.US_ASCII) +
            buildCmd(CommandStateRequest, "{}") +
            buildCmd(CommandSet, """{"fps":60}""")

        // Feed 1 byte at a time to test chunk boundaries
        for (b in stream) {
            parser.feed(byteArrayOf(b), 1)
        }

        assertEquals(4, hellos) // each 1-byte non-WCMD chunk fires onHello once
        assertEquals(2, received.size)
        assertEquals(CommandStateRequest to "{}", received[0])
        assertEquals(CommandSet to """{"fps":60}""", received[1])
    }

    @Test
    fun commandParserFiresSingleHelloPerChunkOfNonCommandBytes() {
        var hellos = 0
        val received = mutableListOf<Pair<Int, String>>()
        val parser = CommandParser(
            onHello = { hellos++ },
            onCommand = { type, payload -> received.add(type to payload) }
        )

        val hello = "HELO".toByteArray(Charsets.US_ASCII)
        parser.feed(hello, hello.size)
        assertEquals(1, hellos)
        assertEquals(0, received.size)
    }

    @Test
    fun encoderSupportParsesAndValidatesBitrateOrdering() {
        assertEquals(12_500_000, EncoderSupport.parseMbps("12.5"))
        assertNull(EncoderSupport.parseMbps("0"))
        assertNull(EncoderSupport.parseMbps("-5"))
        assertNull(EncoderSupport.parseMbps("abc"))
        assertEquals("12.5", EncoderSupport.formatMbps(12_500_000))

        val manual = EncoderSupport.manualSettings("10", "5", "15")
        assertNotNull(manual)
        assertEquals(BitrateSettings(10_000_000, 5_000_000, 15_000_000), manual)

        assertEquals(
            "Min must not exceed bitrate",
            EncoderSupport.validate(VideoCodec.H264, BitrateSettings(5_000_000, 6_000_000, 10_000_000))
        )
        assertEquals(
            "Bitrate must not exceed max",
            EncoderSupport.validate(VideoCodec.H264, BitrateSettings(12_000_000, 5_000_000, 10_000_000))
        )
    }
}
