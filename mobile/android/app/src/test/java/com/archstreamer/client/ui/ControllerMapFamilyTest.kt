package com.archstreamer.client.ui

import org.junit.Assert.assertEquals
import org.junit.Test

class ControllerMapFamilyTest {
    @Test
    fun systemsUseTheirOwnFamily() {
        mapOf(
            "gamecube" to ControllerMapFamily.GameCube,
            "wii" to ControllerMapFamily.GameCube,
            "n64" to ControllerMapFamily.N64,
            "snes" to ControllerMapFamily.Snes,
            "nes" to ControllerMapFamily.Snes,
            "gba" to ControllerMapFamily.Gba,
            "ps2" to ControllerMapFamily.Psx,
            "sega-8-16" to ControllerMapFamily.Standard,
        ).forEach { (key, family) -> assertEquals(key, family, ControllerMapFamily.fromSystemKey(key)) }
    }

    /** They are matched by id, and an unknown one silently becomes Standard. */
    @Test
    fun overlayAndMapFamiliesMatch() {
        assertEquals(
            ControllerMapFamily.entries.map { it.id to it.title },
            OverlaySystemFamily.entries.map { it.id to it.title },
        )
    }
}
