package dev.penge.padlink

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.view.MotionEvent
import android.view.View
import org.json.JSONObject

/* The skin the emulator sent: one image and the live zones on it. Coordinates are image pixels
 * (protocol.md); the view contain-fits the image and scales the zones the same way. */

const val Z_BUTTON = 0
const val Z_DPAD = 1
const val Z_STICK = 2

class Zone(
    val kind: Int,
    val id: Int,                       // button: the libretro bit it presses
    val x: Float, val y: Float, val w: Float, val h: Float,
    val circle: Boolean, val cross: Boolean,
    val digital: Boolean,              // stick: presses direction bits instead of writing axes
    val up: Int, val down: Int, val left: Int, val right: Int,
    val axisX: Int, val axisY: Int,
    val dead: Float,
    val label: String
)

class Skin(val bitmap: Bitmap?, val zones: List<Zone>, val name: String)

fun parseZones(json: String): List<Zone> {
    val list = ArrayList<Zone>()
    val arr = try { JSONObject(json).optJSONArray("zones") } catch (e: Exception) { null } ?: return list
    for (i in 0 until arr.length()) {
        val z = arr.getJSONObject(i)
        val x = z.optDouble("x").toFloat(); val y = z.optDouble("y").toFloat()
        val w = z.optDouble("w").toFloat(); val h = z.optDouble("h").toFloat()
        when (z.optString("kind")) {
            "button" -> list.add(
                Zone(Z_BUTTON, z.optInt("id"), x, y, w, h,
                    z.optString("shape") == "circle", false, false,
                    0, 0, 0, 0, -1, -1, 0f, z.optString("label"))
            )
            "dpad" -> list.add(
                Zone(Z_DPAD, -1, x, y, w, h, false, z.optString("shape") == "cross", false,
                    z.optInt("up", 4), z.optInt("down", 5), z.optInt("left", 6), z.optInt("right", 7),
                    -1, -1, z.optDouble("dead", 0.15).toFloat(), z.optString("label"))
            )
            "stick" -> {
                val ax = z.optJSONArray("axes")
                list.add(
                    Zone(Z_STICK, -1, x, y, w, h, false, false, z.optString("mode", "digital") != "analog",
                        z.optInt("up", 4), z.optInt("down", 5), z.optInt("left", 6), z.optInt("right", 7),
                        if (ax != null && ax.length() > 0) ax.getInt(0) else 0,
                        if (ax != null && ax.length() > 1) ax.getInt(1) else 1,
                        z.optDouble("dead", 0.16).toFloat(), z.optString("label"))
                )
            }
        }
    }
    return list
}

class SkinView(context: Context, private val onState: (bits: Int, axes: IntArray) -> Unit) : View(context) {

    var skin: Skin? = null
        set(v) { field = v; postInvalidate() }
    var pressed = 0                    // for the highlight, whatever is held (touch or pad)
        set(v) { field = v; postInvalidate() }
    var outlines = false
        set(v) { field = v; postInvalidate() }
    var info = ""
        set(v) { field = v; postInvalidate() }

    private val bmpPaint = Paint(Paint.FILTER_BITMAP_FLAG)
    private val fill = Paint().apply { color = Color.argb(70, 255, 255, 255) }
    private val edge = Paint().apply { style = Paint.Style.STROKE; strokeWidth = 2f; color = Color.argb(120, 120, 255, 160) }
    private val knob = Paint().apply { color = Color.argb(140, 255, 255, 255) }
    private val text = Paint().apply { color = Color.rgb(160, 150, 140); textSize = 28f }
    private val textMid = Paint().apply { color = Color.rgb(120, 112, 104); textSize = 34f; textAlign = Paint.Align.CENTER }

    /* contain-fit of the image in the view */
    private var scale = 1f; private var offX = 0f; private var offY = 0f
    private val imgW get() = skin?.bitmap?.width ?: 960
    private val imgH get() = skin?.bitmap?.height ?: 480

    /* every finger keeps the zone it began on, like a real thumb on a stick */
    private val grabbed = HashMap<Int, Int>()            // pointer id -> zone index
    private val at = HashMap<Int, FloatArray>()          // pointer id -> image coords + knob draw
    private val axes = IntArray(4)

    private fun toImg(e: MotionEvent, i: Int): FloatArray =
        floatArrayOf((e.getX(i) - offX) / scale, (e.getY(i) - offY) / scale)

    private fun hit(z: Zone, px: Float, py: Float): Boolean {
        val cx = z.x + z.w / 2; val cy = z.y + z.h / 2
        return if (z.circle) {
            val rx = z.w / 2; val ry = z.h / 2
            ((px - cx) / rx) * ((px - cx) / rx) + ((py - cy) / ry) * ((py - cy) / ry) <= 1f
        } else if (z.cross) {
            val arm = minOf(z.w, z.h) / 2f; val arm2 = minOf(z.w, z.h) / 6f
            (Math.abs(px - cx) <= arm && Math.abs(py - cy) <= arm2) ||
                (Math.abs(py - cy) <= arm && Math.abs(px - cx) <= arm2)
        } else px in z.x..(z.x + z.w) && py in z.y..(z.y + z.h)
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val s = skin ?: return false
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex
                val p = toImg(e, i)
                var zi = s.zones.size - 1
                var found = -1
                while (zi >= 0) { if (hit(s.zones[zi], p[0], p[1])) { found = zi; break }; zi-- }
                grabbed[e.getPointerId(i)] = found       // -1: a finger outside any zone, tracked for nothing
                at[e.getPointerId(i)] = p
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) {
                val pid = e.getPointerId(i); at[pid] = toImg(e, i)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                val pid = e.getPointerId(e.actionIndex)
                grabbed.remove(pid); at.remove(pid)
            }
        }
        recompute()
        return true
    }

    private fun recompute() {
        val s = skin ?: return
        var bits = 0
        axes.fill(0)
        for ((pid, zi) in grabbed) {
            if (zi < 0 || zi >= s.zones.size) continue
            val z = s.zones[zi]; val p = at[pid] ?: continue
            val cx = z.x + z.w / 2; val cy = z.y + z.h / 2
            val dx = p[0] - cx; val dy = p[1] - cy
            val far = Math.hypot(dx.toDouble(), dy.toDouble()).toFloat()
            when (z.kind) {
                Z_BUTTON -> if (hit(z, p[0], p[1])) bits = bits or (1 shl z.id)
                Z_DPAD -> if (far > z.dead * minOf(z.w, z.h) / 2)
                    bits = bits or (if (Math.abs(dx) >= Math.abs(dy)) (if (dx < 0) z.left else z.right)
                                    else (if (dy < 0) z.up else z.down)).let { 1 shl it }
                Z_STICK -> if (z.digital) {
                    if (far > z.dead * z.w / 2) {       // the same thumb geometry the unit's own pad uses
                        if (dy < -0.42f * far) bits = bits or (1 shl z.up)
                        if (dy > 0.42f * far) bits = bits or (1 shl z.down)
                        if (dx < -0.42f * far) bits = bits or (1 shl z.left)
                        if (dx > 0.42f * far) bits = bits or (1 shl z.right)
                    }
                } else if (z.axisX in 0..3 && z.axisY in 0..3) {
                    val half = z.w / 2
                    val r = Math.min(far, half) / half
                    if (r > z.dead) {
                        val g = (r - z.dead) / (1f - z.dead)
                        val ang = Math.atan2(dy.toDouble(), dx.toDouble())
                        axes[z.axisX] = (Math.cos(ang) * g * 32767).toInt().coerceIn(-32768, 32767)
                        axes[z.axisY] = (Math.sin(ang) * g * 32767).toInt().coerceIn(-32768, 32767)
                    }
                }
            }
        }
        onState(bits, axes.copyOf())
        postInvalidate()
    }

    override fun onDraw(c: Canvas) {
        c.drawColor(Color.BLACK)
        val s = skin
        if (s == null) {
            c.drawText("waiting for the car to call", width / 2f, height / 2f, textMid)
            if (info.isNotEmpty()) c.drawText(info, width / 2f, height / 2f + 44f, textMid)
            return
        }
        scale = Math.min(width.toFloat() / imgW, height.toFloat() / imgH)
        offX = (width - imgW * scale) / 2; offY = (height - imgH * scale) / 2
        c.save(); c.translate(offX, offY); c.scale(scale, scale)
        s.bitmap?.let { c.drawBitmap(it, 0f, 0f, bmpPaint) }
        for ((zi, z) in s.zones.withIndex()) {
            val isPressed = z.kind == Z_BUTTON && pressed and (1 shl z.id) != 0 ||
                z.kind != Z_BUTTON && grabbed.containsValue(zi)
            if (isPressed || outlines) paintZone(c, z, isPressed)
        }
        for ((pid, zi) in grabbed) {                     // stick knobs ride under the thumb
            if (zi < 0 || zi >= s.zones.size) continue
            val z = s.zones[zi]
            if (z.kind != Z_STICK) continue
            val p = at[pid] ?: continue
            val cx = z.x + z.w / 2; val cy = z.y + z.h / 2
            val dx = p[0] - cx; val dy = p[1] - cy
            val far = Math.hypot(dx.toDouble(), dy.toDouble()).toFloat()
            val most = z.w / 4
            val by = if (far > most) most / far else 1f
            c.drawCircle(cx + dx * by, cy + dy * by, z.w / 8f, knob)
        }
        c.restore()
        if (info.isNotEmpty()) c.drawText(info, 16f, (height - 16).toFloat(), text)
    }

    private fun paintZone(c: Canvas, z: Zone, on: Boolean) {
        val p = if (on) fill else edge
        when {
            z.circle -> c.drawOval(z.x, z.y, z.x + z.w, z.y + z.h, p)
            z.cross -> {
                val arm = minOf(z.w, z.h) / 2f; val arm2 = minOf(z.w, z.h) / 6f
                val cx = z.x + z.w / 2; val cy = z.y + z.h / 2
                val path = Path()
                path.addRoundRect(cx - arm, cy - arm2, cx + arm, cy + arm2, 12f, 12f, Path.Direction.CW)
                path.addRoundRect(cx - arm2, cy - arm, cx + arm2, cy + arm, 12f, 12f, Path.Direction.CW)
                c.drawPath(path, p)
            }
            else -> c.drawRoundRect(z.x, z.y, z.x + z.w, z.y + z.h, 14f, 14f, p)
        }
        if (z.label.isNotEmpty() && z.kind == Z_BUTTON) {
            c.drawText(z.label, z.x + z.w / 2, z.y + z.h / 2 + 10f, textMid)
        }
    }
}
