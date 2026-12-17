#pragma once
#include <driver/spi_slave.h>
#include "pico_pins.h"

namespace ocrSpi {
constexpr size_t payload=2048, frame=2060;
DMA_ATTR static uint8_t tx[frame] __attribute__((aligned(4)));
static spi_slave_transaction_t transaction;
static bool active, queued;
static void IRAM_ATTR loaded(spi_slave_transaction_t* t){
  gpio_set_level(picoLink::ready,t->user==nullptr);
}
static void idle(){
  gpio_set_level(picoLink::ready,0);
  gpio_set_direction(picoLink::ready,GPIO_MODE_OUTPUT);
}
static bool begin(){
  spi_bus_config_t bus{};
  bus.mosi_io_num=picoLink::spiMosi; bus.miso_io_num=picoLink::spiMiso; bus.sclk_io_num=picoLink::spiSclk;
  bus.quadwp_io_num=-1; bus.quadhd_io_num=-1; bus.max_transfer_sz=frame;
  spi_slave_interface_config_t slave{};
  slave.spics_io_num=picoLink::spiCs; slave.mode=picoLink::spiMode; slave.queue_size=1; slave.post_setup_cb=loaded;
  active=spi_slave_initialize(SPI3_HOST,&bus,&slave,SPI_DMA_CH_AUTO)==ESP_OK;
  return active;
}
static void stop(){
  if(!active)return;
  spi_slave_free(SPI3_HOST); // Discard any outstanding block before reusing its descriptor.
  active=queued=false;
  idle();
}
static constexpr uint32_t crc32(const uint8_t* p,size_t n){
  uint32_t crc=0xffffffffu;
  for(size_t i=0;i<n;++i){
    crc^=p[i];
    for(unsigned bit=0;bit<8;++bit) crc=(crc>>1)^((crc&1)?0xedb88320u:0u);
  }
  return ~crc;
}
constexpr uint8_t check[]={'1','2','3','4','5','6','7','8','9'};
static_assert(crc32(check,sizeof(check))==0xcbf43926u,"SPI CRC-32 check");
static bool queue(uint16_t seq,uint16_t count){
  tx[0]='S'; tx[1]='B'; tx[2]=seq; tx[3]=seq>>8;
  tx[4]=count; tx[5]=count>>8; tx[6]=tx[7]=0;
  memset(tx+12+count,0,payload-count);
  const auto crc=crc32(tx+12,count);
  for(unsigned i=0;i<4;++i) tx[8+i]=crc>>(8*i);
  transaction={};
  transaction.length=frame*8; transaction.tx_buffer=tx;
  transaction.user=(seq&1)?&transaction:nullptr;
  queued=spi_slave_queue_trans(SPI3_HOST,&transaction,0)==ESP_OK;
  return queued;
}
static esp_err_t poll(){
  spi_slave_transaction_t* done=nullptr;
  auto err=spi_slave_get_trans_result(SPI3_HOST,&done,0);
  if(err!=ESP_OK)return err;
  queued=false;
  return done==&transaction && done->trans_len==frame*8?ESP_OK:ESP_FAIL;
}
}
