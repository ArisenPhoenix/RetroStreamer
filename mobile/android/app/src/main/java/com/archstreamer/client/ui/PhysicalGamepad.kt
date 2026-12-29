package com.archstreamer.client.ui

import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import com.archstreamer.client.protocol.ControllerState
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * USB / Bluetooth gamepads exposed through Android's InputDevice stack.
 * Face-button swaps stay in [ClientViewModel]; overlay Action remaps are applied here.
 */
object PhysicalGamepad {
    data class ConnectedPad(
        val deviceId: Int,
        val name: String,
        val descriptor: String,
    )

    fun connectedPads(): List<ConnectedPad> =
        InputDevice.getDeviceIds().asList().mapNotNull { id ->
            val device = InputDevice.getDevice(id) ?: return@mapNotNull null
            if (!isGameController(device)) return@mapNotNull null
            ConnectedPad(
                deviceId = id,
                name = device.name.ifBlank { "Gamepad $id" },
                descriptor = device.descriptor.ifBlank { "android-pad-$id" },
            )
        }

    /**
     * Android hands out SOURCE_GAMEPAD generously: Android TV's `virtual-remote` and
     * `virtual-search` devices claim it, and many Bluetooth keyboards claim SOURCE_JOYSTICK.
     * Counting those as pads hides the touch overlay and routes remote keys through the
     * play tracker, so a pad has to prove itself with a pad button or a real stick.
     */
    fun isGameController(device: InputDevice): Boolean {
        if (device.isVirtual) return false
        if (device.keyboardType == InputDevice.KEYBOARD_TYPE_ALPHABETIC &&
            device.hasKeys(KeyEvent.KEYCODE_A, KeyEvent.KEYCODE_M, KeyEvent.KEYCODE_Z).all { it }
        ) {
            return false
        }
        val sources = device.sources
        val gamepad = sources and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD
        val joystick = sources and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK
        if (!gamepad && !joystick) return false
        val padKeys = device.hasKeys(
            KeyEvent.KEYCODE_BUTTON_A,
            KeyEvent.KEYCODE_BUTTON_B,
            KeyEvent.KEYCODE_BUTTON_X,
            KeyEvent.KEYCODE_BUTTON_Y,
            KeyEvent.KEYCODE_BUTTON_L1,
            KeyEvent.KEYCODE_BUTTON_R1,
            KeyEvent.KEYCODE_BUTTON_START,
            KeyEvent.KEYCODE_BUTTON_SELECT,
        )
        if (padKeys.any { it }) return true
        // hasKeys under-reports on some HID pads, so sticks are the second signal. A
        // remote has neither.
        return device.getMotionRange(MotionEvent.AXIS_X) != null &&
            device.getMotionRange(MotionEvent.AXIS_Y) != null
    }

    fun isGameControllerDeviceId(deviceId: Int): Boolean {
        if (deviceId < 0) return false
        val device = InputDevice.getDevice(deviceId) ?: return false
        return isGameController(device)
    }

    /** Physical key → overlay control kind (for Action remaps). Face cluster is not remappable. */
    fun controlKindForKey(keyCode: Int): OverlayControlKind? = when (keyCode) {
        KeyEvent.KEYCODE_BUTTON_SELECT -> OverlayControlKind.Select
        KeyEvent.KEYCODE_BUTTON_START -> OverlayControlKind.Start
        KeyEvent.KEYCODE_BUTTON_L1 -> OverlayControlKind.ShoulderL
        KeyEvent.KEYCODE_BUTTON_R1 -> OverlayControlKind.ShoulderR
        KeyEvent.KEYCODE_BUTTON_L2 -> OverlayControlKind.ShoulderL2
        KeyEvent.KEYCODE_BUTTON_R2 -> OverlayControlKind.ShoulderR2
        KeyEvent.KEYCODE_BUTTON_THUMBL -> OverlayControlKind.LeftStick
        KeyEvent.KEYCODE_BUTTON_THUMBR -> OverlayControlKind.RightStick
        else -> null
    }
}

/**
 * Accumulates KeyEvent / MotionEvent from a physical pad into [ControllerState].
 * Menu turns the menu on and off. [actionFor] supplies remapped Actions from the
 * shared [ControllerMapProfile] pipeline (same remaps as the overlay).
 */
class PhysicalGamepadTracker(
    private val actionFor: (OverlayControlKind) -> OverlayAction,
    private val onState: (ControllerState) -> Unit,
    private val onMenuClick: () -> Unit,
    private val onFastForward: (Boolean) -> Unit,
    private val onScreenSwap: () -> Unit,
) {
    private var buttons: Int = 0
    private var leftX: Short = 0
    private var leftY: Short = 0
    private var rightX: Short = 0
    private var rightY: Short = 0
    private var leftTrigger: Int = 0
    private var rightTrigger: Int = 0
    private var leftTriggerButton = false
    private var rightTriggerButton = false
    private var leftTriggerAxis = 0f
    private var rightTriggerAxis = 0f
    private var ffFromL2 = false
    private var ffFromR2 = false
    private var ffFromDigital = false
    private var swapFromL2 = false
    private var swapFromR2 = false

    fun reset() {
        clearFastForward()
        buttons = 0
        leftX = 0
        leftY = 0
        rightX = 0
        rightY = 0
        leftTrigger = 0
        rightTrigger = 0
        leftTriggerButton = false
        rightTriggerButton = false
        leftTriggerAxis = 0f
        rightTriggerAxis = 0f
        emit()
    }

    /** @return true if the event was consumed as gamepad input. */
    fun handleKeyEvent(event: KeyEvent): Boolean {
        if (!PhysicalGamepad.isGameControllerDeviceId(event.deviceId)) return false
        val keyCode = event.keyCode
        if (isMenuKey(keyCode)) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                onMenuClick()
            }
            return true
        }
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return true
        }
        val down = event.action == KeyEvent.ACTION_DOWN

        val kind = PhysicalGamepad.controlKindForKey(keyCode)
        if (kind != null) {
            when (kind) {
                OverlayControlKind.ShoulderL2 -> leftTriggerButton = down
                OverlayControlKind.ShoulderR2 -> rightTriggerButton = down
                else -> Unit
            }
            dispatchAction(actionFor(kind), down, fromTriggerKind = kind)
            refreshTriggers()
            emit()
            return true
        }

        val mask = buttonMask(keyCode)
        if (mask == 0) return false
        setButton(mask, down)
        emit()
        return true
    }

    /** @return true if the event was consumed as gamepad input. */
    fun handleMotionEvent(event: MotionEvent): Boolean {
        if (!PhysicalGamepad.isGameControllerDeviceId(event.deviceId)) return false
        val sources = event.source
        val fromStick =
            sources and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK ||
                sources and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD
        if (!fromStick) return false

        val device = InputDevice.getDevice(event.deviceId)
        // Xbox-style pads put the right stick on AXIS_Z / AXIS_RZ (centered -1..1).
        // DualSense and generic HID put L2/R2 on those axes as 0..1 triggers, with the
        // right stick on AXIS_RX / AXIS_RY. Reading a trigger-shaped RZ as stick Y drops ZR.
        val zIsTrigger = isTriggerShaped(motionRange(device, MotionEvent.AXIS_Z, sources))
        val rzIsTrigger = isTriggerShaped(motionRange(device, MotionEvent.AXIS_RZ, sources))

        val (lx, ly) = stickToShorts(
            event.getAxisValue(MotionEvent.AXIS_X),
            event.getAxisValue(MotionEvent.AXIS_Y),
        )
        leftX = lx
        leftY = ly
        val (rx, ry) = stickToShorts(
            if (zIsTrigger) event.getAxisValue(MotionEvent.AXIS_RX)
            else firstAxis(event, MotionEvent.AXIS_Z, MotionEvent.AXIS_RX),
            if (rzIsTrigger) event.getAxisValue(MotionEvent.AXIS_RY)
            else firstAxis(event, MotionEvent.AXIS_RZ, MotionEvent.AXIS_RY),
        )
        rightX = rx
        rightY = ry

        leftTriggerAxis = strongestTrigger(
            event,
            device,
            MotionEvent.AXIS_LTRIGGER,
            MotionEvent.AXIS_BRAKE,
            if (zIsTrigger) MotionEvent.AXIS_Z else -1,
        )
        rightTriggerAxis = strongestTrigger(
            event,
            device,
            MotionEvent.AXIS_RTRIGGER,
            MotionEvent.AXIS_GAS,
            if (rzIsTrigger) MotionEvent.AXIS_RZ else -1,
        )
        refreshTriggers()

        val hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
        setButton(ControllerState.BUTTON_DPAD_LEFT, hatX < -0.5f)
        setButton(ControllerState.BUTTON_DPAD_RIGHT, hatX > 0.5f)
        setButton(ControllerState.BUTTON_DPAD_UP, hatY < -0.5f)
        setButton(ControllerState.BUTTON_DPAD_DOWN, hatY > 0.5f)

        emit()
        return true
    }

    /** Synthetic remappable press (PadController.dispatch / tests). */
    fun handleSyntheticRemappable(kind: OverlayControlKind, down: Boolean) {
        when (kind) {
            OverlayControlKind.ShoulderL2 -> leftTriggerButton = down
            OverlayControlKind.ShoulderR2 -> rightTriggerButton = down
            else -> Unit
        }
        dispatchAction(actionFor(kind), down, fromTriggerKind = kind)
        refreshTriggers()
        emit()
    }

    private fun dispatchAction(
        action: OverlayAction,
        down: Boolean,
        fromTriggerKind: OverlayControlKind? = null,
    ) {
        when (action) {
            OverlayAction.FastForward -> {
                if (fromTriggerKind == OverlayControlKind.ShoulderL2 ||
                    fromTriggerKind == OverlayControlKind.ShoulderR2
                ) {
                    // refreshTriggers owns L2/R2 → FF.
                    return
                }
                if (ffFromDigital != down) {
                    ffFromDigital = down
                    publishFastForward()
                }
            }
            OverlayAction.Menu -> if (down) onMenuClick()
            OverlayAction.ScreenSwap -> {
                if (fromTriggerKind == OverlayControlKind.ShoulderL2 ||
                    fromTriggerKind == OverlayControlKind.ShoulderR2
                ) {
                    // refreshTriggers owns L2/R2 → ScreenSwap edges.
                    return
                }
                if (down) onScreenSwap()
            }
            OverlayAction.ButtonA -> setButton(ControllerState.BUTTON_A, down)
            OverlayAction.ButtonB -> setButton(ControllerState.BUTTON_B, down)
            OverlayAction.ButtonX -> setButton(ControllerState.BUTTON_X, down)
            OverlayAction.ButtonY -> setButton(ControllerState.BUTTON_Y, down)
            OverlayAction.ButtonL -> setButton(ControllerState.BUTTON_LEFT_SHOULDER, down)
            OverlayAction.ButtonR -> setButton(ControllerState.BUTTON_RIGHT_SHOULDER, down)
            OverlayAction.ButtonL2 -> {
                if (fromTriggerKind != OverlayControlKind.ShoulderL2) {
                    leftTriggerButton = down
                }
            }
            OverlayAction.ButtonR2 -> {
                if (fromTriggerKind != OverlayControlKind.ShoulderR2) {
                    rightTriggerButton = down
                }
            }
            OverlayAction.Select -> setButton(ControllerState.BUTTON_BACK, down)
            OverlayAction.Start -> setButton(ControllerState.BUTTON_START, down)
            OverlayAction.LeftStick -> setButton(ControllerState.BUTTON_LEFT_STICK, down)
            OverlayAction.RightStick -> setButton(ControllerState.BUTTON_RIGHT_STICK, down)
            OverlayAction.Default -> Unit
        }
    }

    private fun refreshTriggers() {
        val l2 = actionFor(OverlayControlKind.ShoulderL2)
        val r2 = actionFor(OverlayControlKind.ShoulderR2)
        val l2Down = leftTriggerButton || leftTriggerAxis > 0.1f
        val r2Down = rightTriggerButton || rightTriggerAxis > 0.1f

        when (l2) {
            OverlayAction.FastForward -> {
                leftTrigger = 0
                val l2FfDown = leftTriggerButton || leftTriggerAxis > FF_TRIGGER_THRESHOLD
                if (ffFromL2 != l2FfDown) {
                    ffFromL2 = l2FfDown
                    publishFastForward()
                }
                if (swapFromL2) {
                    swapFromL2 = false
                }
            }
            OverlayAction.ScreenSwap -> {
                leftTrigger = 0
                if (ffFromL2) {
                    ffFromL2 = false
                    publishFastForward()
                }
                if (l2Down && !swapFromL2) {
                    swapFromL2 = true
                    onScreenSwap()
                } else if (!l2Down) {
                    swapFromL2 = false
                }
            }
            else -> {
                if (ffFromL2) {
                    ffFromL2 = false
                    publishFastForward()
                }
                swapFromL2 = false
                leftTrigger = if (l2 == OverlayAction.ButtonL2 || l2 == OverlayAction.Default) {
                    triggerLevel(leftTriggerButton, leftTriggerAxis)
                } else {
                    0
                }
            }
        }

        when (r2) {
            OverlayAction.FastForward -> {
                rightTrigger = 0
                val r2FfDown = rightTriggerButton || rightTriggerAxis > FF_TRIGGER_THRESHOLD
                if (ffFromR2 != r2FfDown) {
                    ffFromR2 = r2FfDown
                    publishFastForward()
                }
                if (swapFromR2) {
                    swapFromR2 = false
                }
            }
            OverlayAction.ScreenSwap -> {
                rightTrigger = 0
                if (ffFromR2) {
                    ffFromR2 = false
                    publishFastForward()
                }
                if (r2Down && !swapFromR2) {
                    swapFromR2 = true
                    onScreenSwap()
                } else if (!r2Down) {
                    swapFromR2 = false
                }
            }
            else -> {
                if (ffFromR2) {
                    ffFromR2 = false
                    publishFastForward()
                }
                swapFromR2 = false
                rightTrigger = if (r2 == OverlayAction.ButtonR2 || r2 == OverlayAction.Default) {
                    triggerLevel(rightTriggerButton, rightTriggerAxis)
                } else {
                    0
                }
            }
        }
    }

    private fun clearFastForward() {
        if (ffFromL2 || ffFromR2 || ffFromDigital) {
            ffFromL2 = false
            ffFromR2 = false
            ffFromDigital = false
            onFastForward(false)
        }
    }

    /** Drop sticky L2/R2/digital FF so a menu Off is not overridden by hold. */
    fun clearFastForwardHold() {
        clearFastForward()
    }

    private fun publishFastForward() {
        onFastForward(ffFromL2 || ffFromR2 || ffFromDigital)
    }

    private fun emit() {
        onState(
            ControllerState(
                buttons = buttons,
                leftX = leftX,
                leftY = leftY,
                rightX = rightX,
                rightY = rightY,
                leftTrigger = leftTrigger,
                rightTrigger = rightTrigger,
            ),
        )
    }

    private fun setButton(mask: Int, down: Boolean) {
        if (mask == 0) return
        buttons = if (down) buttons or mask else buttons and mask.inv()
    }

    companion object {
        /** Radius of the dead circle (about 12%); matches the desktop client. */
        private const val DEADZONE = 0.12f
        /**
         * L2/R2 remapped to FF: DualSense analog rest noise sits above 0.1 and was
         * flickering hold-FF (F1 VSync desync → stuck Custom@200%).
         */
        private const val FF_TRIGGER_THRESHOLD = 0.45f

        /** Menu / PS center — the menu's on/off. Back stays with the remote's step-out. */
        private fun isMenuKey(keyCode: Int): Boolean =
            keyCode == KeyEvent.KEYCODE_BUTTON_MODE ||
                keyCode == KeyEvent.KEYCODE_HOME ||
                keyCode == KeyEvent.KEYCODE_MENU

        private fun buttonMask(keyCode: Int): Int = when (keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> ControllerState.BUTTON_A
            KeyEvent.KEYCODE_BUTTON_B -> ControllerState.BUTTON_B
            KeyEvent.KEYCODE_BUTTON_X -> ControllerState.BUTTON_X
            KeyEvent.KEYCODE_BUTTON_Y -> ControllerState.BUTTON_Y
            KeyEvent.KEYCODE_BUTTON_L1 -> ControllerState.BUTTON_LEFT_SHOULDER
            KeyEvent.KEYCODE_BUTTON_R1 -> ControllerState.BUTTON_RIGHT_SHOULDER
            KeyEvent.KEYCODE_BUTTON_THUMBL -> ControllerState.BUTTON_LEFT_STICK
            KeyEvent.KEYCODE_BUTTON_THUMBR -> ControllerState.BUTTON_RIGHT_STICK
            KeyEvent.KEYCODE_BUTTON_START -> ControllerState.BUTTON_START
            KeyEvent.KEYCODE_BUTTON_SELECT -> ControllerState.BUTTON_BACK
            KeyEvent.KEYCODE_DPAD_UP -> ControllerState.BUTTON_DPAD_UP
            KeyEvent.KEYCODE_DPAD_DOWN -> ControllerState.BUTTON_DPAD_DOWN
            KeyEvent.KEYCODE_DPAD_LEFT -> ControllerState.BUTTON_DPAD_LEFT
            KeyEvent.KEYCODE_DPAD_RIGHT -> ControllerState.BUTTON_DPAD_RIGHT
            else -> 0
        }

        private fun triggerLevel(buttonDown: Boolean, axis: Float): Int {
            if (buttonDown) return 0xFFFF
            if (axis <= 0.1f) return 0
            return (axis.coerceIn(0f, 1f) * 0xFFFF).roundToInt().coerceIn(0, 0xFFFF)
        }

        /**
         * One stick as a pair: nothing inside the dead circle, then the magnitude is
         * rescaled from 0 at its edge to 1 at the rim, direction kept. Gating each axis
         * alone snaps a slight diagonal to one direction.
         */
        private fun stickToShorts(x: Float, y: Float): Pair<Short, Short> {
            val magnitude = hypot(x, y)
            if (magnitude <= DEADZONE) return Pair(0.toShort(), 0.toShort())
            val factor = min(1f, (magnitude - DEADZONE) / (1f - DEADZONE)) / magnitude
            fun conv(v: Float): Short = (v * factor * Short.MAX_VALUE).roundToInt()
                .coerceIn(-Short.MAX_VALUE.toInt(), Short.MAX_VALUE.toInt())
                .toShort()
            return Pair(conv(x), conv(y))
        }

        private fun firstAxis(event: MotionEvent, primary: Int, fallback: Int): Float {
            val a = event.getAxisValue(primary)
            if (abs(a) > 0.01f) return a
            return event.getAxisValue(fallback)
        }

        private fun motionRange(device: InputDevice?, axis: Int, source: Int): InputDevice.MotionRange? {
            if (device == null) return null
            return device.getMotionRange(axis, source) ?: device.getMotionRange(axis)
        }

        /** 0..1 (rest at the low end). Centered sticks are about -1..1 and stay sticks. */
        private fun isTriggerShaped(range: InputDevice.MotionRange?): Boolean {
            if (range == null || range.max <= range.min) return false
            return range.min >= -0.05f
        }

        /**
         * Strongest candidate wins. A noisy AXIS_RTRIGGER rest value must not hide a
         * real press on GAS or a trigger-shaped AXIS_RZ.
         */
        private fun strongestTrigger(
            event: MotionEvent,
            device: InputDevice?,
            vararg axes: Int,
        ): Float {
            var best = 0f
            for (axis in axes) {
                if (axis < 0) continue
                val mag = triggerMagnitude(
                    event.getAxisValue(axis),
                    motionRange(device, axis, event.source),
                )
                if (mag > best) best = mag
            }
            return best
        }

        private fun triggerMagnitude(value: Float, range: InputDevice.MotionRange?): Float {
            if (range != null && range.max > 1.5f && range.min >= -0.05f) {
                val span = range.max - range.min
                if (span <= 0f) return 0f
                val norm = ((value - range.min) / span).coerceIn(0f, 1f)
                return if (norm > 0.01f) norm else 0f
            }
            if (value > 0.01f) return value.coerceIn(0f, 1f)
            if (value < -0.01f && range != null && range.min < -0.25f) {
                val span = range.max - range.min
                if (span <= 0f) return 0f
                val norm = ((value - range.min) / span).coerceIn(0f, 1f)
                return if (norm > 0.01f) norm else 0f
            }
            return 0f
        }
    }
}
