// SPDX-License-Identifier: GPL-3.0-or-later
DefinitionBlock ("DSDT.aml", "DSDT", 0x02, "QCOMM ", "DBYW09  ", 0x00000001)
{
    Scope (\_SB)
    {
        Include ("Pep_lpi.asl")

        Device (UFS0)
        {
            Name (_HID, "QCOM24A5")
            Name (_UID, 0x0)
            Name (_CCA, 0x0)
            Method (_STA, 0, NotSerialized)
            {
                Return (0xF)
            }
            Method (_CRS, 0, NotSerialized)
            {
                Name (RBUF, ResourceTemplate ()
                {
                    Memory32Fixed (ReadWrite, 0x01D84000, 0x0001C000)
                    Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, , , ) { 297 }
                })
                Return (RBUF)
            }

            Device (DEV0)
            {
                Method (_ADR, 0, NotSerialized)
                {
                    Return (0x8)
                }
                Method (_RMV, 0, NotSerialized)
                {
                    Return (0x0)
                }
            }
        }
    }
}
