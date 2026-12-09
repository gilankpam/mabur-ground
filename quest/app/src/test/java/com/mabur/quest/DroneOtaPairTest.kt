package com.mabur.quest

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class DroneOtaPairTest {
    @Test fun minorOfTag() = assertEquals("v0.4", DroneOtaManager.minorOf("v0.4.0"))
    @Test fun minorOfEmpty() = assertNull(DroneOtaManager.minorOf(""))
}
