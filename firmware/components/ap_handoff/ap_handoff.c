#include "ap_handoff.h"
#include <string.h>
int ap_handoff_prepare(const ap_handoff_io_t *io,uint8_t table[AP_HANDOFF_TABLE_BYTES]) {
  if(!io||!table||!io->read||!io->write||!io->erase||!io->table_valid)return -1;
  uint8_t block[256];
  /* Unknown journal contents are never erased by normal firmware. */
  for(uint32_t n=0;n<0x1000;n+=sizeof(block)) {
    if(!io->read(AP_HANDOFF_JOURNAL+n,block,sizeof(block),io->ctx))return -1;
    for(size_t i=0;i<sizeof(block);i++)if(block[i]!=0xff)return -1;
  }
  if(!io->read(AP_HANDOFF_TABLE,table,AP_HANDOFF_TABLE_BYTES,io->ctx)||
     !io->table_valid(table,AP_HANDOFF_TABLE_BYTES,io->ctx))return -1;
  if(!io->erase(AP_HANDOFF_BACKUP,0x1000,io->ctx)||
     !io->write(AP_HANDOFF_BACKUP,table,AP_HANDOFF_TABLE_BYTES,io->ctx))return -1;
  for(uint32_t n=0;n<AP_HANDOFF_TABLE_BYTES;n+=sizeof(block)) {
    if(!io->read(AP_HANDOFF_BACKUP+n,block,sizeof(block),io->ctx)||memcmp(block,table+n,sizeof(block)))return -1;
  }
  /* Marker LAST: every possible partial marker already has a fully verified
   * backup. No app/table/identity/record/Recovery byte is written here. */
  uint32_t marker=AP_HANDOFF_MARKER,observed=0xffffffff;
  bool wrote=io->write(AP_HANDOFF_JOURNAL,&marker,sizeof(marker),io->ctx);
  if(!io->read(AP_HANDOFF_JOURNAL,&observed,sizeof(observed),io->ctx))return 2;
  if(observed==0xffffffff)return -1;
  return wrote&&observed==marker?1:2;
}
