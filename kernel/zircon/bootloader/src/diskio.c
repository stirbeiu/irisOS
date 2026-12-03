// Copyright 2017 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <stdio.h>
#include <string.h>

#include <efi/protocol/block-io.h>
#include <efi/protocol/disk-io.h>
#include <efi/protocol/loaded-image.h>
#include <efi/protocol/device-path.h>
#include <efi/protocol/device-path-to-text.h>

#include <zircon/hw/gpt.h>

#include "osboot.h"

static bool path_node_match(efi_device_path_protocol* a,
                            efi_device_path_protocol* b) {
    size_t alen = a->Length[0] | (a->Length[1] << 8);
    size_t blen = b->Length[0] | (b->Length[1] << 8);
    if (alen != blen) {
        return false;
    }
    if (memcmp(a, b, alen)) {
        return false;
    }
    return true;
}

static efi_device_path_protocol* path_node_next(efi_device_path_protocol* node) {
    if (node->Type == DEVICE_PATH_END) {
        return NULL;
    }
    return ((void*) node) + (node->Length[0] | (node->Length[1] << 8));
}

static bool path_prefix_match(efi_device_path_protocol* path,
                              efi_device_path_protocol* prefix) {
    if ((path == NULL) || (prefix == NULL)) {
        return false;
    }
    for (;;) {
        if (prefix->Type == DEVICE_PATH_END) {
            return true;
        }
        if (!path_node_match(path, prefix)) {
            return false;
        }
        if ((path = path_node_next(path)) == NULL) {
            return false;
        }
        prefix = path_node_next(prefix);
    }
}

static void print_path(efi_boot_services* bs, efi_device_path_protocol* path) {
    efi_device_path_to_text_protocol* ptt;
    efi_status status = bs->LocateProtocol(&DevicePathToTextProtocol, NULL, (void**) &ptt);
    if (status != EFI_SUCCESS) {
        printf("<cannot print path>");
        return;
    }
    char16_t* txt = ptt->ConvertDevicePathToText(path, false, false);
    if (txt == NULL) {
        printf("<cannot print path>");
        return;
    }
    puts16(txt);
    printf("\n");
    bs->FreePool(txt);
}

typedef struct {
    efi_disk_io_protocol* io;
    efi_handle h;
    efi_boot_services* bs;
    efi_handle img;
    uint64_t first;
    uint64_t last;
    uint32_t blksz;
    uint32_t id;
} disk_t;

static efi_status disk_read(disk_t* disk, size_t offset, void* data, size_t length) {
    uint64_t size = (disk->last - disk->first) * disk->blksz;

    if ((offset > size) || ((size - offset) < length)) {
        return EFI_INVALID_PARAMETER;
    }

    return disk->io->ReadDisk(disk->io, disk->id, (disk->first * disk->blksz) + offset, length, data);
}

static void disk_close(disk_t* disk) {
    disk->bs->CloseProtocol(disk->h, &DiskIoProtocol, disk->img, NULL);
}

static int disk_find_boot(efi_handle img, efi_system_table* sys,
                          bool verbose, disk_t* disk) {
    bool found = false;
    efi_boot_services* bs = sys->BootServices;
    efi_handle* list;
    size_t count;
    efi_status status;
    efi_loaded_image_protocol* li;

    status = bs->OpenProtocol(img, &LoadedImageProtocol, (void**) &li, img, NULL,
                              EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
    if (status != EFI_SUCCESS) {
        return -1;
    }

    efi_device_path_protocol* imgdevpath;
    status = bs->OpenProtocol(li->DeviceHandle, &DevicePathProtocol,
                              (void**) &imgdevpath, img, NULL,
                              EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
    if (status != EFI_SUCCESS) {
        goto fail_open_devpath;
    }

    if (verbose) {
        printf("BootLoader Path: ");
        print_path(bs, li->FilePath);
        printf("BootLoader Device: ");
        print_path(bs, imgdevpath);
    }

    status = bs->LocateHandleBuffer(ByProtocol, &BlockIoProtocol, NULL, &count, &list);
    if (status != EFI_SUCCESS) {
        printf("find_boot_disk() - no block io devices found\n");
        goto fail_get_list;
    }

    for (size_t n = 0; n < count; n++) {
        efi_block_io_protocol* bio;
        status = bs->OpenProtocol(list[n], &BlockIoProtocol, (void**) &bio, img, NULL,
                                  EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
        if (status != EFI_SUCCESS) {
            continue;
        }

        efi_device_path_protocol* path;
        status = bs->OpenProtocol(list[n], &DevicePathProtocol, (void**) &path, img, NULL,
                                  EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
        if (status != EFI_SUCCESS) {
            bs->CloseProtocol(list[n], &BlockIoProtocol, img, NULL);
            continue;
        }

        bool match = false;

        // if a non-logical partition, check for match
        if (!bio->Media->LogicalPartition && bio->Media->MediaPresent) {
            match = path_prefix_match(imgdevpath, path);
        }

        if (verbose) {
            printf("BlockIO Device: ");
            print_path(bs, path);
            printf("              : #%zu, %zuMB%s%s%s%s%s%s\n", n,
                bio->Media->LastBlock * bio->Media->BlockSize / 1024 / 1024,
                bio->Media->RemovableMedia ? " Removable" : "",
                bio->Media->MediaPresent ? " Present" : "",
                bio->Media->LogicalPartition ? " Logical" : "",
                bio->Media->ReadOnly ? " RO" : "",
                bio->Media->WriteCaching ? " WC" : "",
                match ? " BootDevice" : "");
        }

        if (match && !found) {
            status = bs->OpenProtocol(list[n], &DiskIoProtocol, (void**) &disk->io, img, NULL,
                                      EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
            if (status != EFI_SUCCESS) {
                printf("find_boot_disk() - cannot get disk io protocol\n");
            } else {
                disk->first = 0;
                disk->last = bio->Media->LastBlock;
                disk->id = bio->Media->MediaId;
                disk->blksz = bio->Media->BlockSize;
                disk->h = list[n];
                disk->img = img;
                disk->bs = bs;
                found = true;
            }
        }

        bs->CloseProtocol(list[n], &BlockIoProtocol, img, NULL);
        bs->CloseProtocol(list[n], &DevicePathProtocol, img, NULL);
    }

    bs->FreePool(list);

fail_get_list:
    bs->CloseProtocol(li->DeviceHandle, &DevicePathProtocol, img, NULL);

fail_open_devpath:
    bs->CloseProtocol(img, &LoadedImageProtocol, img, NULL);

    return found ? 0 : -1;
}

static uint8_t GUID_ZIRCON_A[] = GUID_ZIRCON_A_VALUE;
static uint8_t GUID_ZIRCON_B[] = GUID_ZIRCON_B_VALUE;

static int disk_find_kernel(disk_t* disk, bool verbose) {
    gpt_header_t gpt;
    efi_status status = disk_read(disk, disk->blksz, &gpt, sizeof(gpt));
    if (status != EFI_SUCCESS) {
        return -1;
    }

    if (gpt.magic != GPT_MAGIC) {
        printf("gpt - bad magic!\n");
        return -1;
    }

    if (verbose) {
        printf("gpt: size:    %u\n", gpt.size);
        printf("gpt: current: %zu\n", gpt.current);
        printf("gpt: backup:  %zu\n", gpt.backup);
        printf("gpt: first:   %zu\n", gpt.first);
        printf("gpt: last:    %zu\n", gpt.last);
        printf("gpt: entries: %zu\n", gpt.entries);
        printf("gpt: e.count: %u\n", gpt.entries_count);
        printf("gpt: e.size:  %u\n", gpt.entries_size);
    }

    if ((gpt.magic != GPT_MAGIC) ||
        (gpt.size != GPT_HEADER_SIZE) ||
        (gpt.entries_size != GPT_ENTRY_SIZE) ||
        (gpt.entries_count > 256)) {
        printf("gpt - malformed header\n");
        return -1;
    }

    gpt_entry_t* table;
    size_t tsize = gpt.entries_count * gpt.entries_size;

    status = disk->bs->AllocatePool(EfiLoaderData, tsize, (void**) &table);
    if (status != EFI_SUCCESS) {
        printf("gpt - allocation failure\n");
        return -1;
    }

    status = disk_read(disk, disk->blksz * gpt.entries, table, tsize);
    if (status != EFI_SUCCESS) {
        disk->bs->FreePool(table);
        printf("gpt - io error\n");
        return -1;
    }

    bool found = false;
    for (unsigned n = 0; n < gpt.entries_count; n++) {
        if ((table[n].first == 0) ||
            (table[n].last == 0) ||
            (table[n].last < table[n].first)) {
            // ignore empty or bogus entries
            continue;
        }

        const char* type;
        if (!memcmp(table[n].type, GUID_ZIRCON_A, sizeof(GUID_ZIRCON_A))) {
            type = "zircon-a";
            disk->first = table[n].first;
            disk->last = table[n].last;
            found = true;
        } else if (!memcmp(table[n].type, GUID_ZIRCON_B, sizeof(GUID_ZIRCON_B))) {
            type = "zircon-b";
        } else {
            type = "unknown";
        }

        if (verbose) {
            char name[GPT_NAME_LEN/2];
            for (unsigned i = 0; i < GPT_NAME_LEN/2 ; i++) {
                unsigned c = table[n].name[i*2 + 0] | (table[n].name[i*2 + 1] << 8);
                if ((c != 0) && ((c < ' ') || (c > 127))) {
                    c = '.';
                }
                name[i] = c;
            }
            name[GPT_NAME_LEN/2 - 1] = 0;
            printf("#%03d %zu..%zu %zx name='%s' type='%s'\n",
                   n, table[n].first, table[n].last, table[n].flags, name, type);
        }
    }
    disk->bs->FreePool(table);

    return found ? 0 : -1;
}

void* image_load_from_disk(efi_handle img, efi_system_table* sys, size_t* _sz) {
    static bool verbose = false;
    static uint8_t sector[512];
    efi_boot_services* bs = sys->BootServices;
    disk_t disk;

    if (disk_find_boot(img, sys, verbose, &disk) < 0) {
        printf("Cannot find bootloader disk.\n");
        return NULL;
    }

    if (disk_find_kernel(&disk, verbose)) {
        printf("Cannot find ZIRCON partition on bootloader disk.\n");
        goto fail0;
    }

    efi_status status = disk_read(&disk, 0, sector, 512);
    if (status != EFI_SUCCESS) {
        goto fail0;
    }

    size_t sz = image_getsize(sector, 512);
    if (sz == 0) {
        printf("ZIRCON partition has no valid header\n");
        goto fail0;
    }

    size_t pages = (sz + 4095) / 4096;
    void* image;
    status = bs->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, (efi_physical_addr*) &image);
    if (status != EFI_SUCCESS) {
        printf("Failed to allocate %zu bytes to load ZIRCON image\n", sz);
        goto fail0;
    }

    status = disk_read(&disk, 0, image, sz);
    if (status != EFI_SUCCESS) {
        printf("Failed to read image from ZIRCON partition\n");
        goto fail1;
    }

    if (identify_image(image, sz) != IMAGE_COMBO) {
        printf("ZIRCON parition has no valid image\n");
        goto fail1;
    }

    *_sz = sz;
    return image;

fail1:
    bs->FreePages((efi_physical_addr) image, pages);
fail0:
    disk_close(&disk);
    return NULL;
}

static bool gpt_name_eq_ascii(const uint8_t* utf16_name, const char* ascii) {
    for (unsigned i = 0; i < GPT_NAME_LEN / 2; i++) {
        uint16_t c = (uint16_t)utf16_name[i * 2] | ((uint16_t)utf16_name[i * 2 + 1] << 8);
        if (ascii[i] == '\0') {
            return c == 0;
        }
        if (c != (uint16_t)(uint8_t)ascii[i]) {
            return false;
        }
    }
    return false;
}

static uint32_t calc_gpt_crc32(const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

int find_active_ab_slot(efi_handle img, efi_system_table* sys, char* out_slot) {
    if (out_slot) *out_slot = 'a';
    efi_boot_services* bs = sys->BootServices;

    size_t sz = 0;
    efi_handle* list = NULL;
    efi_status status = bs->LocateHandle(ByProtocol, &BlockIoProtocol, NULL, &sz, NULL);
    if (status != EFI_BUFFER_TOO_SMALL) {
        return -1;
    }
    if (bs->AllocatePool(EfiLoaderData, sz, (void**)&list) != EFI_SUCCESS) {
        return -1;
    }
    if (bs->LocateHandle(ByProtocol, &BlockIoProtocol, NULL, &sz, list) != EFI_SUCCESS) {
        bs->FreePool(list);
        return -1;
    }

    int found_ab = -1;
    for (size_t n = 0; n < sz / sizeof(efi_handle); n++) {
        efi_block_io_protocol* bio = NULL;
        if (bs->OpenProtocol(list[n], &BlockIoProtocol, (void**)&bio, img, NULL,
                             EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL) != EFI_SUCCESS) {
            continue;
        }
        if (bio->Media->LogicalPartition || !bio->Media->MediaPresent || bio->Media->BlockSize < 512) {
            bs->CloseProtocol(list[n], &BlockIoProtocol, img, NULL);
            continue;
        }

        efi_disk_io_protocol* dio = NULL;
        if (bs->OpenProtocol(list[n], &DiskIoProtocol, (void**)&dio, img, NULL,
                             EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL) != EFI_SUCCESS) {
            bs->CloseProtocol(list[n], &BlockIoProtocol, img, NULL);
            continue;
        }

        gpt_header_t gpt;
        if (dio->ReadDisk(dio, bio->Media->MediaId, bio->Media->BlockSize, sizeof(gpt), &gpt) == EFI_SUCCESS &&
            gpt.magic == GPT_MAGIC &&
            gpt.size == GPT_HEADER_SIZE &&
            gpt.entries_size == GPT_ENTRY_SIZE &&
            gpt.entries_count > 0 && gpt.entries_count <= 256) {
            size_t tsize = gpt.entries_count * gpt.entries_size;
            gpt_entry_t* table = NULL;
            if (bs->AllocatePool(EfiLoaderData, tsize, (void**)&table) == EFI_SUCCESS) {
                if (dio->ReadDisk(dio, bio->Media->MediaId, bio->Media->BlockSize * gpt.entries, tsize, table) == EFI_SUCCESS) {
                    bool has_a = false, has_b = false;
                    uint64_t attr_a = 0, attr_b = 0;
                    unsigned idx_a = 0, idx_b = 0;
                    for (unsigned i = 0; i < gpt.entries_count; i++) {
                        if (table[i].first == 0 || table[i].last < table[i].first) continue;
                        if (gpt_name_eq_ascii(table[i].name, "System_A")) {
                            has_a = true;
                            attr_a = table[i].flags;
                            idx_a = i;
                        } else if (gpt_name_eq_ascii(table[i].name, "System_B")) {
                            has_b = true;
                            attr_b = table[i].flags;
                            idx_b = i;
                        }
                    }
                    if (has_a && has_b) {
                        uint32_t prio_a = (uint32_t)((attr_a >> 48) & 0x0Fu);
                        uint32_t tries_a = (uint32_t)((attr_a >> 52) & 0x07u);
                        uint32_t ok_a = (uint32_t)((attr_a >> 55) & 0x01u);
                        bool boot_a = (ok_a != 0) || (tries_a > 0);

                        uint32_t prio_b = (uint32_t)((attr_b >> 48) & 0x0Fu);
                        uint32_t tries_b = (uint32_t)((attr_b >> 52) & 0x07u);
                        uint32_t ok_b = (uint32_t)((attr_b >> 55) & 0x01u);
                        bool boot_b = (ok_b != 0) || (tries_b > 0);

                        char sel = (boot_b && (!boot_a || prio_b > prio_a)) ? 'b' : 'a';
                        if (out_slot) {
                            *out_slot = sel;
                        }

                        /* If selected slot is unconfirmed, decrement tries and commit updated GPT */
                        bool needs_update = false;
                        if (sel == 'a' && ok_a == 0 && tries_a > 0) {
                            tries_a--;
                            table[idx_a].flags = (table[idx_a].flags & ~(0x7ULL << 52)) | (((uint64_t)tries_a & 0x7ULL) << 52);
                            needs_update = true;
                        } else if (sel == 'b' && ok_b == 0 && tries_b > 0) {
                            tries_b--;
                            table[idx_b].flags = (table[idx_b].flags & ~(0x7ULL << 52)) | (((uint64_t)tries_b & 0x7ULL) << 52);
                            needs_update = true;
                        }

                        if (needs_update && !bio->Media->ReadOnly) {
                            /* Recompute partition entries array CRC32 */
                            gpt.entries_crc = calc_gpt_crc32(table, tsize);

                            /* Recompute primary GPT header CRC32 */
                            gpt.crc32 = 0;
                            gpt.crc32 = calc_gpt_crc32(&gpt, gpt.size);

                            /* Commit Primary Partition Entries (LBA 2) and Header (LBA 1) */
                            dio->WriteDisk(dio, bio->Media->MediaId, bio->Media->BlockSize * gpt.entries, tsize, table);
                            dio->WriteDisk(dio, bio->Media->MediaId, bio->Media->BlockSize * gpt.current, sizeof(gpt), &gpt);

                            /* Commit Backup GPT if present */
                            if (gpt.backup > 0) {
                                gpt_header_t backup_gpt;
                                uint64_t backup_hdr_offset = bio->Media->BlockSize * gpt.backup;
                                if (dio->ReadDisk(dio, bio->Media->MediaId, backup_hdr_offset, sizeof(backup_gpt), &backup_gpt) == EFI_SUCCESS &&
                                    backup_gpt.magic == GPT_MAGIC &&
                                    backup_gpt.size == GPT_HEADER_SIZE) {
                                    backup_gpt.entries_crc = gpt.entries_crc;
                                    backup_gpt.crc32 = 0;
                                    backup_gpt.crc32 = calc_gpt_crc32(&backup_gpt, backup_gpt.size);

                                    if (backup_gpt.entries > 0) {
                                        dio->WriteDisk(dio, bio->Media->MediaId, bio->Media->BlockSize * backup_gpt.entries, tsize, table);
                                    }
                                    dio->WriteDisk(dio, bio->Media->MediaId, backup_hdr_offset, sizeof(backup_gpt), &backup_gpt);
                                }
                            }

                            if (bio->FlushBlocks) {
                                bio->FlushBlocks(bio);
                            }
                        }

                        found_ab = 0;
                    }
                }
                bs->FreePool(table);
            }
        }

        bs->CloseProtocol(list[n], &DiskIoProtocol, img, NULL);
        bs->CloseProtocol(list[n], &BlockIoProtocol, img, NULL);
        if (found_ab == 0) break;
    }

    bs->FreePool(list);
    return found_ab;
}
