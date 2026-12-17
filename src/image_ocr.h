#pragma once
#include <LittleFS.h>
#include <MD5Builder.h>
#include "ocr_spi.h"

namespace imageOcr {
enum Phase { Idle, Upload, Drain, Ready, Send, Ack, Ok, Text, Raw, End, Done, Failed };
static Phase phase = Idle;
static constexpr size_t limit = 1048576, slice = 8192;
static constexpr char path[] = "/ocr-upload.jpg";
static constexpr char textPath[] = "/ocr-result.txt";
static File file;
static String docType;
static size_t remaining, rawUsed, chunkIndex;
static MD5Builder md5;
static String status = "Select an image.", result, line, digest, language;
static uint32_t transferStartUs;
static size_t total, received, sent, used, pos, requestBytes;
static uint32_t since;
static bool useSpi;
static bool mounted, lineOverflow, accepted;
static uint8_t chunk[1024];
static bool ownsUart(){return phase>=Drain && phase<=End;}
static const char* const steps[]={"idle","web upload","before request","waiting for ready","sending upload","waiting for upload ack","waiting for ok","reading text header","receiving raw text chunk","reading <END>","done","failed"};
static bool cooling(){return phase==Failed && millis()-since<12000UL;}
static bool busy(){return (phase>=Upload && phase<=End) || cooling();}
static void change(Phase next, const String& message){phase=next; since=millis(); status=message;}
static void finish(Phase next, const String& message){
  if(next==Failed && docType.length())
    Serial.printf("Document failed at %s: %s (chunk %u, buffered %u, remaining %u)\n",
                  steps[phase],message.c_str(),unsigned(chunkIndex),unsigned(rawUsed),unsigned(remaining));
  ocrSpi::stop();
  file.close(); if(mounted) LittleFS.remove(path);
  if(next==Failed){result=""; if(mounted) LittleFS.remove(textPath);}
  change(next,message);
}
static size_t freeBytes(){
  if(!mounted) return 0;
  const size_t capacity=LittleFS.totalBytes(), occupied=LittleFS.usedBytes();
  return occupied<capacity?capacity-occupied:0;
}
static void storageFail(const char* step, size_t actual=0){
  Serial.printf("ESP32 storage: %s; image=%u received=%u actual=%u free=%u mounted=%d\n",
    step,unsigned(total),unsigned(received),unsigned(actual),unsigned(freeBytes()),int(mounted));
  finish(Failed,String("ESP32 storage: ")+step);
}
static void uploadSent(){
  const uint32_t elapsedUs=micros()-transferStartUs;
  Serial.printf("%s %s transfer: %u bytes sent, %.3f ms, %.2f KB/s\n",
                docType.length()?"Document":"Image",useSpi?"SPI":"UART",
                unsigned(sent),elapsedUs/1000.0,elapsedUs?sent*1000.0/elapsedUs:0.0);
  if(docType.length()){
    file.close();
    if(!LittleFS.remove(path)){storageFail("delete sent document");return;}
  }
  change(Ok,docType.length()?"Waiting for document verification...":"Waiting for image verification...");
}
static void reply(String message){
  if(useSpi && message=="err spi"){finish(Failed,"Luckfox: err spi");return;}
  if(docType.length()){
    if(docType=="pdf" && message=="err password"){finish(Failed,"This PDF is password-protected.");return;}
    if(message=="err type"){finish(Failed,"err type — unsupported document format.");return;}
    if(message=="err extract"){finish(Failed,"err extract — Luckfox could not extract document text.");return;}
    if(message=="err size"){finish(Failed,"err size — document or result exceeds the allowed size.");return;}
    if(message=="err md5"){finish(Failed,"err md5 — document checksum mismatch.");return;}
    if(message=="err timeout"){finish(Failed,"err timeout — Luckfox timed out.");return;}
  }
  if(message=="err lang"){
    finish(Failed,"Luckfox: err lang — selected language is unsupported or its OCR data is missing."); return;
  }
  if(message=="err size" || message=="err storage" || message=="err timeout" || message=="err md5" || message=="err ocr"){
    finish(Failed,message=="err storage"?"Luckfox storage: err storage":message); return;
  }
  if(phase==Ready && message=="ready"){
    transferStartUs=micros();
    change(Send,docType.length()?"Sending document...":"Sending image...");
  }
  else if(phase==Ack && message=="ack"){
    if(sent==total) uploadSent();
    else change(Send,"Sent "+String(sent)+" / "+String(total)+" bytes");
  } else if(phase==Ok && message=="ok"){
    ocrSpi::stop();
    change(Text,docType.length()?"Waiting for extracted text...":"Reading OCR text...");
  }
  else if(phase==Text && docType.length()){
    Serial.printf("Document text header: %s\n",message.c_str());
    if(!message.startsWith("text ")){finish(Failed,"Invalid document text header.");return;}
    const String length=message.substring(5);
    remaining=0;
    if(!length.length()){finish(Failed,"Missing document text length.");return;}
    for(char c:length){
      if(c<'0' || c>'9'){finish(Failed,"Invalid document text length.");return;}
      remaining=remaining*10+(c-'0');
      if(remaining>limit){finish(Failed,"err size — text exceeds 1048576 bytes.");return;}
    }
    if(remaining>freeBytes()){storageFail("insufficient free space for extracted text");return;}
    file=LittleFS.open(textPath,"w");
    if(!file){storageFail("open extracted text");return;}
    rawUsed=0; chunkIndex=0;
    change(remaining?Raw:End,remaining?"Receiving extracted text...":"Waiting for <END>...");
  } else if(phase==End){
    if(message=="<END>") finish(Done,"Document extraction complete.");
    else finish(Failed,"Expected <END> after document text.");
  }
  else if(phase==Text){
    if(message=="<END>") finish(Done,"OCR complete.");
    else if(result.length()+message.length()+1>32768 || !result.reserve(result.length()+message.length()+1))
      finish(Failed,"OCR result exceeds available text space.");
    else {result+=message; result+='\n';}
  }
}
static void service(){
  if(phase==Upload){if(millis()-since>=15000UL) finish(Failed,"Upload timed out."); return;}
  if(phase<Drain || phase>End) return;
  if(phase==Drain){
    for(unsigned i=0;i<512 && Serial2.available();++i) Serial2.read();
    if(!Serial2.available()){
      String header=String(useSpi?"s":"")+(docType.length()?"doc ":"img ")+String(total)+" "+digest+" "+(docType.length()?docType:language)+"\n";
      if(Serial2.availableForWrite()>=int(header.length())){
        Serial2.print(header); change(Ready,"Waiting for ready...");
      }
    }
  } else if(useSpi && phase==Send && ocrSpi::queued){
    const auto err=ocrSpi::poll();
    if(err==ESP_OK){
      sent+=used; used=0;
      if(sent==total) uploadSent();
    } else if(err!=ESP_ERR_TIMEOUT){finish(Failed,"ESP32: err spi — invalid block transaction.");return;}
  } else if(!useSpi && phase==Send){
    if(!used){
      used=min(sizeof(chunk),total-sent); pos=0;
      const size_t count=file.read(chunk,used);
      if(count!=used){storageFail("read upload",count);return;}
    }
    size_t n=min(used-pos,size_t(max(0,Serial2.availableForWrite())));
    if(n) pos+=Serial2.write(chunk+pos,n);
    if(pos==used){sent+=used; used=0; change(Ack,"Waiting for ack: "+String(sent)+" / "+String(total)+" bytes");}
  }
  for(unsigned i=0;i<512 && phase>=Ready && phase<=End && Serial2.available();++i){
    if(phase==Raw){
      const size_t target=min(sizeof(chunk),remaining);
      if(rawUsed<target) chunk[rawUsed++]=uint8_t(Serial2.read());
      if(rawUsed==target){
        const size_t written=file.write(chunk,target);
        if(written!=target){storageFail("write extracted text",written);return;}
        static constexpr uint8_t ack[]={'a','c','k','\n'};
        if(Serial2.write(ack,sizeof(ack))!=sizeof(ack)){
          finish(Failed,"Could not send text chunk ack.");return;
        }
        Serial2.flush(true); // TX only: never discard incoming bytes.
        Serial.printf("Document chunk %u: received and saved %u bytes; ack sent\n",
                      unsigned(chunkIndex++),unsigned(target));
        remaining-=target; rawUsed=0;
        if(!remaining) file.close();
        change(remaining?Raw:End,remaining?"Receiving extracted text...":"Waiting for <END>...");
      }
      continue;
    }
    char c=char(Serial2.read());
    if(c=='\n'){
      if(lineOverflow){finish(Failed,"OCR reply line too long.");return;}
      reply(line); line="";
      // Stop the line reader at the header newline; the next byte is raw.
      if(phase==Raw) break;
    } else if(!lineOverflow && (line.length()>=8192 || !line.concat(c))) lineOverflow=true;
  }
  if(useSpi && phase==Send && !ocrSpi::queued){
    if(!ocrSpi::active && !ocrSpi::begin()){finish(Failed,"ESP32: err spi — slave initialization failed.");return;}
    used=min(ocrSpi::payload,total-sent);
    const size_t count=file.read(ocrSpi::tx+12,used);
    if(count!=used){storageFail("read SPI upload",count);return;}
    if(!ocrSpi::queue(sent/ocrSpi::payload,used)){finish(Failed,"ESP32: err spi — could not queue block.");return;}
    change(Send,"SPI block "+String(sent/ocrSpi::payload)+": "+String(sent)+" / "+String(total)+" bytes sent");
  }
  if(phase>=Drain && phase<=End && millis()-since >= (phase==Ready?5000UL:(useSpi && phase==Send)?12000UL:phase==Text?180000UL:(phase==Raw || phase==End)?8000UL:15000UL))
    finish(Failed,"err timeout ("+status+")");
}
}
