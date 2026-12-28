package dev.penge.padlink

import android.app.Activity
import android.content.Context
import android.hardware.input.InputManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import java.net.InetAddress
import java.net.NetworkInterface

/* One screen, always on: the skin the car sent, or the waiting line. Touch on the skin and a
 * paired gamepad (or any pad the phone sees) make the same unified report; the status line says
 * who is calling. Long-press the status line to show the zone outlines. */

class MainActivity : Activity() {

    private lateinit var view: SkinView
    private lateinit var status: TextView
    private lateinit var client: Client
    private val handler = Handler(Looper.getMainLooper())

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        @Suppress("DEPRECATION")
        window.decorView.systemUiVisibility =
            (android.view.View.SYSTEM_UI_FLAG_FULLSCREEN or android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY)

        client = Client(applicationContext.filesDir) { runOnUiThread { refresh() } }
        view = SkinView(this) { bits, axes -> client.setTouch(bits, axes) }
        status = TextView(this).apply {
            textSize = 13f; setTextColor(0xFFBFB4A8.toInt()); setPadding(12, 8, 12, 8)
            setOnLongClickListener { view.outlines = !view.outlines; refresh(); true }
        }
        val root = FrameLayout(this)
        root.addView(view, FrameLayout.LayoutParams(-1, -1))
        root.addView(status, FrameLayout.LayoutParams(-2, -2))
        setContentView(root)
        client.start()
        poll()
    }

    /* ---- the physical pads: dark until the next release (Client.GAMEPAD), kept wired for it ---- */

    private val padButtons = HashMap<Int, Int>()      // active gamepad buttons -> libretro bits
    private var padAxisSet = IntArray(4)

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (!Client.GAMEPAD) return super.onKeyDown(keyCode, event)
        val bit = mapKey(keyCode)
        if (bit < 0) return super.onKeyDown(keyCode, event)
        if (event.repeatCount == 0) {
            padButtons[keyCode] = bit
            client.setPad(composePad(), padAxisSet, true)
        }
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (!Client.GAMEPAD) return super.onKeyUp(keyCode, event)
        if (padButtons.remove(keyCode) != null) client.setPad(composePad(), padAxisSet, true)
        return if (mapKey(keyCode) < 0) super.onKeyUp(keyCode, event) else true
    }

    private fun composePad(): Int {
        var b = 0
        for (bit in padButtons.values) b = b or (1 shl bit)
        return b
    }

    /* the RetroArch-style mapping of protocol.md: SOUTH->B, EAST->A, WEST->Y, NORTH->X */
    private fun mapKey(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> 0
        KeyEvent.KEYCODE_BUTTON_B -> 8
        KeyEvent.KEYCODE_BUTTON_X -> 1
        KeyEvent.KEYCODE_BUTTON_Y -> 9
        KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_MENU -> 2
        KeyEvent.KEYCODE_BUTTON_START -> 3
        KeyEvent.KEYCODE_DPAD_UP -> 4
        KeyEvent.KEYCODE_DPAD_DOWN -> 5
        KeyEvent.KEYCODE_DPAD_LEFT -> 6
        KeyEvent.KEYCODE_DPAD_RIGHT -> 7
        KeyEvent.KEYCODE_BUTTON_L1 -> 10
        KeyEvent.KEYCODE_BUTTON_R1 -> 11
        KeyEvent.KEYCODE_BUTTON_L2 -> 12
        KeyEvent.KEYCODE_BUTTON_R2 -> 13
        KeyEvent.KEYCODE_BUTTON_THUMBL, KeyEvent.KEYCODE_DPAD_CENTER -> 14
        KeyEvent.KEYCODE_BUTTON_THUMBR -> 15
        else -> -1
    }

    /* Presence only: the axes themselves arrive as events, and the keep-alive covers the wire. */
    private fun isPad(d: android.view.InputDevice): Boolean =
        !d.isVirtual && (d.sources == android.view.InputDevice.SOURCE_GAMEPAD ||
            d.sources and android.view.InputDevice.SOURCE_CLASS_JOYSTICK != 0)

    private fun poll() {
        if (Client.GAMEPAD) {
            var seen = padButtons.isNotEmpty()
            try {
                val im = getSystemService(Context.INPUT_SERVICE) as InputManager
                for (id in im.inputDeviceIds) {
                    val d = im.getInputDevice(id) ?: continue
                    if (isPad(d)) { seen = true; break }
                }
            } catch (e: Exception) { /* a device came and went mid-read */ }
            if (seen != client.padSeen) client.setPad(composePad(), padAxisSet, seen)
        }
        refresh()
        handler.postDelayed({ poll() }, 20)
    }

    /* the sticks: live axis values come on generic motion events */
    override fun onGenericMotionEvent(event: android.view.MotionEvent): Boolean {
        if (!Client.GAMEPAD) return false
        val d = event.device ?: return false
        if (!isPad(d)) return false
        val axes = IntArray(4)
        axes[0] = axis(event, android.view.MotionEvent.AXIS_X)
        axes[1] = axis(event, android.view.MotionEvent.AXIS_Y)
        axes[2] = axis(event, android.view.MotionEvent.AXIS_RX)
        axes[3] = axis(event, android.view.MotionEvent.AXIS_RY)
        if (axes[2] == 0 && axes[3] == 0) {                             // older pads put the right stick on RZ/Z
            axes[2] = axis(event, android.view.MotionEvent.AXIS_RZ)
            axes[3] = axis(event, android.view.MotionEvent.AXIS_Z)
        }
        padAxisSet = axes
        client.setPad(composePad(), axes, true)
        return true
    }

    private fun axis(event: android.view.MotionEvent, id: Int): Int {   // -1..1 with a dead circle, into -32767..32767
        val n = (event.getAxisValue(id).coerceIn(-1f, 1f) * 32767f).toInt()
        val d0 = 0.15f * 32767f
        val a = kotlin.math.abs(n)
        return if (a < d0) 0 else ((a - d0) / (32767f - d0) * 32767f).toInt() * (if (n < 0) -1 else 1)
    }

    /* ---- the status line ---- */

    private fun refresh() {
        view.skin = client.skin
        view.pressed = client.buttonsNow
        status.text = if (!client.connected) {
            "PadLink · waiting on ${Client.PORT} · phone ${hotspotIp()} · hotspot on?"
        } else {
            val s = client.skin
            "${client.app.ifEmpty { "the car" }} · ${client.console} · " +
                (if (client.game.isNotEmpty()) "\"" + client.game + "\" · " else "") +
                (if (s != null) s.name.ifEmpty { "skin" } + " · " else "no skin · ") +
                (if (Client.GAMEPAD) "pad ${if (client.padSeen) "on" else "off"} · " else "") + "seq ${client.seq}"
        }
    }

    private fun hotspotIp(): String = try {
        NetworkInterface.getNetworkInterfaces().asSequence()
            .filter { it.isUp && !it.isLoopback }
            .flatMap { it.inetAddresses.asSequence() }
            .filter { it is InetAddress && it.isSiteLocalAddress }
            .map { it.hostAddress ?: "?" }.firstOrNull() ?: "no address"
    } catch (e: Exception) { "?" }
}
