package dev.penge.padlink

import android.graphics.BitmapFactory
import android.os.Build
import android.util.Log
import org.json.JSONObject
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest

/* The PadLink v1 phone half: a server on one socket, and the unified input report.
 * Touch zones and a physical gamepad are kept apart and OR-ed into one INPUT, sent on every
 * change and at least every two seconds (protocol.md). */

class Client(private val files: java.io.File, private val listener: () -> Unit) {

    companion object {
        const val PORT = 47388
        const val GAMEPAD = false      // physical pad passthrough: dark until the next release, wire unchanged (bit0 stays 0)
        private const val TAG = "padlink"
    }

    @Volatile var connected = false
    @Volatile var app = ""
    @Volatile var console = ""
    @Volatile var game = ""
    @Volatile var padSeen = false
    @Volatile var skin: Skin? = null
    @Volatile var seq = 0
        private set

    private var out: DataOutputStream? = null
    private var touchBits = 0
    private var touchAxes = IntArray(4)
    private var padBits = 0
    private var padAxes = IntArray(4)
    private val queue = java.util.concurrent.LinkedBlockingQueue<ByteArray>()   // no socket writes on the UI thread

    fun start() {
        Thread {
            loadCached()
            val server = ServerSocket(PORT)
            while (true) {
                val s = server.accept()
                try { serve(s) } catch (e: Exception) { Log.i(TAG, "the line ended: $e") }
                synchronized(this) { out = null; connected = false; touchBits = 0; touchAxes = IntArray(4); queue.clear() }
                listener()
                try { s.close() } catch (_: Exception) { }
            }
        }.apply { name = "padlink-server"; isDaemon = true }.start()

        Thread {                                       // the wire: only this thread writes INPUT
            while (true) {
                val b = try { queue.take() } catch (e: Exception) { continue }
                try { frame(34, b) } catch (e: Exception) { }   // gone: the server thread notices and resets
            }
        }.apply { name = "padlink-sender"; isDaemon = true }.start()

        Thread {                                       // the keep-alive half of INPUT
            while (true) {
                Thread.sleep(2000)
                if (connected) synchronized(this) { send() }
            }
        }.apply { name = "padlink-keepalive"; isDaemon = true }.start()
    }

    private fun serve(s: Socket) {
        s.tcpNoDelay = true
        val i = DataInputStream(s.inputStream)
        synchronized(this) { out = DataOutputStream(s.outputStream); connected = true; app = ""; console = ""; game = "" }
        listener()
        frame(32, JSONObject().put("proto", 1).put("phone", Build.MODEL).toString().toByteArray())
        val cached = cacheHash()
        frame(33, cached ?: ByteArray(16))
        var png = ByteArray(0)
        var man = ByteArray(0)
        var expectPng = 0
        while (true) {
            val type = rd16(i) ?: return
            val len = rd16(i) ?: return
            val p = ByteArray(len)
            i.readFully(p)
            when (type) {
                1 -> try {
                    val j = JSONObject(p.toString(Charsets.UTF_8))
                    app = j.optString("app"); console = j.optString("console"); game = j.optString("game")
                    listener()
                } catch (e: Exception) { Log.w(TAG, "HELLO: $e") }
                2 -> try { expectPng = JSONObject(p.toString(Charsets.UTF_8)).getInt("size"); png = ByteArray(0); man = ByteArray(0) }
                    catch (e: Exception) { Log.w(TAG, "LAYOUT_HEADER: $e") }
                6 -> man = p
                3 -> { png += p; if (png.size >= expectPng) { /* whole: wait for DONE */ } }
                5 -> {
                    val dig = MessageDigest.getInstance("MD5").digest(png + man)
                    storeCached(dig, png, man)
                    skin = Skin(BitmapFactory.decodeByteArray(png, 0, png.size), parseZones(man.toString(Charsets.UTF_8)), name(man))
                    listener()
                }
                4 -> Log.i(TAG, "the unit says our skin is current")
                15 -> return
                else -> { }
            }
        }
    }

    private fun name(man: ByteArray): String =
        try { JSONObject(man.toString(Charsets.UTF_8)).optString("name") } catch (e: Exception) { "" }

    private fun rd16(i: DataInputStream): Int? {
        val a = i.read(); if (a < 0) return null
        val b = i.read(); if (b < 0) return null
        return a or (b shl 8)
    }

    private fun frame(type: Int, payload: ByteArray) {
        val o = out ?: return
        synchronized(o) {
            o.write(type and 0xFF); o.write(type shr 8 and 0xFF)
            o.write(payload.size and 0xFF); o.write(payload.size shr 8 and 0xFF)
            o.write(payload)
            o.flush()
        }
    }

    /* ---- the two hands: what the fingers do, and what the pad does ---- */

    fun setTouch(bits: Int, axes: IntArray) = synchronized(this) {
        if (bits == touchBits && axes contentEquals touchAxes) return
        touchBits = bits; touchAxes = axes; send()
    }

    fun setPad(bits: Int, axes: IntArray, seen: Boolean) = synchronized(this) {
        if (bits == padBits && axes contentEquals padAxes && seen == padSeen) return
        padBits = bits; padAxes = axes; padSeen = seen; send()
    }

    /* composes what the hands do now and hands it to the sender thread; caller holds the lock.
     * A newer state makes queued older ones pointless, so the queue keeps one at most. */
    private fun send() {
        val buttons = touchBits or padBits
        val axes = IntArray(4) { if (Math.abs(touchAxes[it]) >= Math.abs(padAxes[it])) touchAxes[it] else padAxes[it] }
        seq = (seq + 1) and 0xFFFF
        val flags = (if (padSeen) 1 else 0) or (if (touchBits != 0) 2 else 0)
        val b = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
        b.putInt(buttons)
        for (a in axes) b.putShort(a.toShort())
        b.putShort(seq.toShort())
        b.put(flags.toByte()); b.put(0)
        queue.clear()
        queue.offer(b.array())
        listener()
    }

    val buttonsNow: Int get() = synchronized(this) { touchBits or padBits }

    /* ---- the skin cache: the hash is over the wire bytes, so the store is verbatim ---- */

    private fun cacheHash(): ByteArray? = try {
        val f = java.io.File(files, "hash.bin")
        if (f.length() == 16L) f.readBytes() else null
    } catch (e: Exception) { null }

    private fun storeCached(hash: ByteArray, png: ByteArray, man: ByteArray) {
        try {
            java.io.File(files, "hash.bin").writeBytes(hash)
            java.io.File(files, "skin.png").writeBytes(png)
            java.io.File(files, "manifest.bin").writeBytes(man)
        } catch (e: Exception) { Log.w(TAG, "cache: $e") }
    }

    private fun loadCached() {
        try {
            val png = java.io.File(files, "skin.png")
            val man = java.io.File(files, "manifest.bin")
            if (png.exists() && man.exists()) {
                val bytes = man.readBytes()
                skin = Skin(BitmapFactory.decodeByteArray(png.readBytes(), 0, png.length().toInt()),
                    parseZones(bytes.toString(Charsets.UTF_8)), name(bytes))
                listener()
            }
        } catch (e: Exception) { Log.w(TAG, "cache load: $e") }
    }
}
