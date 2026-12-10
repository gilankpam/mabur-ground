package com.mabur.quest

import org.junit.Assert.assertEquals
import org.junit.Test

class CoreErrorTest {
    @Test fun cardOpenFailureKeepsTheCardAndMapsTheReason() {
        assertEquals(
            "USB card 2: Card busy or permission denied. Replug the dongle and press Connect.",
            mapCoreError("USB card 2 failed to open: claim failed rc=-3")
        )
    }

    @Test fun unknownCardOpenReasonIsShownRaw() {
        assertEquals("USB card 1 failed to open: open failed", mapCoreError("USB card 1 failed to open: open failed"))
    }

    @Test fun plainReasonMaps() {
        assertEquals("CPE relay connection lost. Press Connect to restart.", mapCoreError("relay lost"))
    }
}
