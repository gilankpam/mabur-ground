package com.mabur.quest

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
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

    @Test fun resultForThePendingDeviceCounts() {
        assertTrue(UsbCardHelper.resultBelongsTo("a", "a"))
    }

    @Test fun staleOrUnknownResultIsIgnored() {
        assertFalse(UsbCardHelper.resultBelongsTo("a", "b"))
        assertFalse(UsbCardHelper.resultBelongsTo("a", null))
        assertFalse(UsbCardHelper.resultBelongsTo(null, "a"))
    }

    @Test fun onlyTheNativeCardIdsAreSupported() {
        assertTrue(UsbCardHelper.isSupportedId(0x0bda, 0x8812))
        assertTrue(UsbCardHelper.isSupportedId(0x2357, 0x0122))
        assertFalse(UsbCardHelper.isSupportedId(0x0bda, 0x8153))
        assertFalse(UsbCardHelper.isSupportedId(0x2357, 0x0001))
    }

    @Test fun gsTakesEveryCardEvenWithRelay() {
        assertEquals(Int.MAX_VALUE, UsbCardHelper.usbMax(true, true))
        assertEquals(Int.MAX_VALUE, UsbCardHelper.usbMax(true, false))
    }

    @Test fun spotterTakesOneCardOrNoneWithRelay() {
        assertEquals(1, UsbCardHelper.usbMax(false, false))
        assertEquals(0, UsbCardHelper.usbMax(false, true))
    }

    @Test fun relayAloneIsARadio() {
        assertTrue(UsbCardHelper.hasRadio(0, true))
        assertTrue(UsbCardHelper.hasRadio(2, false))
        assertFalse(UsbCardHelper.hasRadio(0, false))
    }
}
