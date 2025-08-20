//
// kernel.cpp
//
// Circle - A C++ bare metal environment for Raspberry Pi
// Copyright (C) 2014-2018  R. Stange <rsta2@o2online.de>
// 
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "kernel.h"
#include <circle/string.h>
#include <circle/logger.h>

#define DRIVE		"0:"
//#define DRIVE		"USB:"
//#define DRIVE		"FD:"

#define FILENAME	"/circle.txt"

LOGMODULE("kernel");

static const char FromKernel[] = "kernel";

PARTITION VolToPart[FF_VOLUMES] = {
    {0, 1},    // Volume 0: SD card, partition 1 (first partition)
    {0, 2}     // Volume 1: SD card, partition 2 (second partition)
};

// Partition entry structure (16 bytes)
struct MBRPartitionEntry {
    uint8_t boot;          // 0x80 = bootable
    uint8_t startCHS[3];   // obsolete
    uint8_t type;          // partition type
    uint8_t endCHS[3];     // obsolete
    uint32_t startLBA;     // little-endian
    uint32_t numSectors;   // little-endian
};


CKernel::CKernel (void)
:	m_Screen (m_Options.GetWidth (), m_Options.GetHeight ()),
	m_Timer (&m_Interrupt),
	m_Logger (m_Options.GetLogLevel (), &m_Timer),
	m_USBHCI (&m_Interrupt, &m_Timer),
	m_EMMC (&m_Interrupt, &m_Timer, &m_ActLED)
{
	m_ActLED.Blink (5);	// show we are alive
}

CKernel::~CKernel (void)
{
}

boolean CKernel::Initialize (void)
{
	boolean bOK = TRUE;

	if (bOK)
	{
		bOK = m_Screen.Initialize ();
	}

	if (bOK)
	{
		bOK = m_Serial.Initialize (115200);
	}

	if (bOK)
	{
		CDevice *pTarget = m_DeviceNameService.GetDevice (m_Options.GetLogDevice (), FALSE);
		if (pTarget == 0)
		{
			pTarget = &m_Screen;
		}

		bOK = m_Logger.Initialize (pTarget);
	}

	if (bOK)
	{
		bOK = m_Interrupt.Initialize ();
	}

	if (bOK)
	{
		bOK = m_Timer.Initialize ();
	}

	if (bOK)
	{
		bOK = m_USBHCI.Initialize ();
	}

	if (bOK)
	{
		bOK = m_EMMC.Initialize ();
	}

	return bOK;
}

TShutdownMode CKernel::Run (void)
{
	LOGNOTE("Compile time: " __DATE__ " " __TIME__);

	DisplayPartitionTable();
	ResizeSecondPartition();

	// Mount file system
	if (f_mount (&m_FileSystem, DRIVE, 1) != FR_OK)
	{
		LOGERR("Cannot mount drive: %s", DRIVE);
	}

	// Show contents of root directory
	DIR Directory;
	FILINFO FileInfo;
	FRESULT Result = f_findfirst (&Directory, &FileInfo, DRIVE "/", "*");
	for (unsigned i = 0; Result == FR_OK && FileInfo.fname[0]; i++)
	{
		if (!(FileInfo.fattrib & (AM_HID | AM_SYS)))
		{
			CString FileName;
			FileName.Format ("%-19s", FileInfo.fname);

			LOGNOTE("%s, %d", (const char *) FileName.c_str(), FileName.GetLength ());
		}

		Result = f_findnext (&Directory, &FileInfo);
	}

	// Unmount file system
	if (f_mount (0, DRIVE, 0) != FR_OK)
	{
		LOGERR("Cannot unmount drive: %s", DRIVE);
	}

	return ShutdownHalt;
}

void CKernel::DisplayPartitionTable()
{
    uint8_t mbr[512];
    m_EMMC.Seek(0);
    int ret = m_EMMC.Read(mbr, 512);
    if (ret < 0) {
        LOGNOTE("Failed to read MBR %d\n", ret);
        return;
    }

    MBRPartitionEntry *partitions = reinterpret_cast<MBRPartitionEntry*>(mbr + 0x1BE);

    for (int i = 0; i < 4; ++i) {
        MBRPartitionEntry &p = partitions[i];

        if (p.type == 0) {
            LOGNOTE("Partition %d: <empty>\n", i+1);
            continue;
        }

        LOGNOTE(
            "Partition %d:\n  Boot: 0x%02X\n  Type: 0x%02X\n  Start LBA: %u\n  Num Sectors: %u\n",
            i+1, p.boot, p.type, p.startLBA, p.numSectors
        );
    }
}

void CKernel::ResizeSecondPartition()
{
    // 1️⃣ Read the MBR
    uint8_t mbr[512];
    m_EMMC.Seek(0);
    int ret = m_EMMC.Read(mbr, 512);
    if (ret < 0) {
        LOGNOTE("Failed to read MBR %d\n", ret);
        return;
    }

    // 2️⃣ Get partition entries
    MBRPartitionEntry *partitions = reinterpret_cast<MBRPartitionEntry*>(mbr + 0x1BE);
    MBRPartitionEntry &p2 = partitions[1]; // partition 2

    if (p2.type == 0) {
        LOGNOTE("Partition 2 is empty, cannot resize\n");
        return;
    }

    if (p2.numSectors > 20480) // 10meg
    {
	    LOGNOTE("Partition two has already been resized");
	    return;
    }

    // 3️⃣ Calculate total sectors
    uint64_t totalBlocks = m_EMMC.GetSize() / 512;
    if (p2.startLBA >= totalBlocks) {
        LOGNOTE("Partition 2 start LBA beyond device size\n");
        return;
    }

    // 4️⃣ Resize partition 2 to fill remaining space
    p2.numSectors = static_cast<uint32_t>(totalBlocks - p2.startLBA);

    LOGNOTE(
        "Resizing Partition 2:\n  Start LBA: %u\n  New Num Sectors: %u\n",
        p2.startLBA, p2.numSectors
    );

    // 5️⃣ Write MBR back
    ret = m_EMMC.Seek(0);
    if (ret < 0) {
        LOGNOTE("Failed to seek to MBR\n");
        return;
    }

    ret = m_EMMC.Write(mbr, 512);
    if (ret < 0) {
        LOGNOTE("Failed to write updated MBR\n");
        return;
    }

    LOGNOTE("Partition 2 resized successfully. Formating .\n");

    // Define format options
    MKFS_PARM opt;
    opt.fmt = FM_EXFAT;   // filesystem type
    opt.n_fat = 1;        // number of FATs (1 is fine)
    opt.align = 0;        // allocation unit alignment (0 = default)
    opt.n_root = 0;       // root entries (0 = default)
    opt.au_size = 0;      // allocation unit size (0 = default)

    static UINT work[32 * 1024];
    FRESULT fr;
    fr = f_mkfs("1:", &opt, work, sizeof(work));

    if (fr != FR_OK) {
        LOGNOTE("f_mkfs failed: %d\n", fr);
        return;
    }

    LOGNOTE("Partition 2 formatted as ExFAT successfully.\n");
}
