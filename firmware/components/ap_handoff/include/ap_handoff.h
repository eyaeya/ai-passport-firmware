#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define AP_HANDOFF_TABLE 0x8000u
#define AP_HANDOFF_JOURNAL 0x6b8000u
#define AP_HANDOFF_BACKUP 0x6b9000u
#define AP_HANDOFF_TABLE_BYTES 0xc00u
#define AP_HANDOFF_MARKER 0x49505234u
/* Negative: no marker was dispatched, normal app remains eligible to boot.
 * Positive: durable or ambiguous marker; retain owner and reboot into installer.
 * The existing bootloader interprets every non-FF marker as Recovery. */
typedef struct {
  bool (*read)(uint32_t,void *,size_t,void *);
  bool (*write)(uint32_t,const void *,size_t,void *);
  bool (*erase)(uint32_t,size_t,void *);
  bool (*table_valid)(const uint8_t *,size_t,void *);
  void *ctx;
} ap_handoff_io_t;
int ap_handoff_prepare(const ap_handoff_io_t *io,uint8_t scratch[AP_HANDOFF_TABLE_BYTES]);
/* Platform adapter for the configured layout. Does not restart by itself. */
int ap_handoff_prepare_esp(void);
bool ap_handoff_layout_valid_esp(void);
/* Split-layout app initialization checks only the layout and descriptor.
 * Preparing the handoff independently verifies the whole Recovery image. */
bool ap_handoff_staged_ready_esp(void);
