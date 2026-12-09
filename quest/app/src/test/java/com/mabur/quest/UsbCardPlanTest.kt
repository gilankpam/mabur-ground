package com.mabur.quest

import org.junit.Assert.assertEquals
import org.junit.Test

class UsbCardPlanTest {
    @Test fun deniedDeviceIsSkipped() {
        assertEquals(listOf("b"), UsbCardHelper.planCards(listOf("a", "b"), setOf("b"), Int.MAX_VALUE))
    }

    @Test fun allDeniedIsEmpty() {
        assertEquals(emptyList<String>(), UsbCardHelper.planCards(listOf("a", "b"), emptySet(), Int.MAX_VALUE))
    }

    @Test fun maxOneTakesTheFirstGranted() {
        assertEquals(listOf("a"), UsbCardHelper.planCards(listOf("a", "b"), setOf("a", "b"), 1))
    }

    @Test fun keepsDeviceListOrder() {
        assertEquals(listOf("a", "b", "c"), UsbCardHelper.planCards(listOf("a", "b", "c"), setOf("c", "b", "a"), Int.MAX_VALUE))
    }
}
