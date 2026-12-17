#pragma once
#include <esp_partition.h>
#include <mbedtls/sha256.h>

namespace voiceModel {
constexpr size_t chunk=8192, sector=4096;
struct Record { uint32_t magic, size; uint8_t hash[32]; uint8_t padding[8]; };
constexpr uint32_t verified=0x314d5356;
static size_t expected=0, received=0, requestBytes=0;
static uint32_t touched=0;
static bool accepted=false;
static const char* error=nullptr;
static String owner;
static Record record{};
static uint8_t buffer[chunk];
static const esp_partition_t* target(const char** reason=nullptr){
  if(reason)*reason="The running partition table has no partition named model.";
  // Match the dedicated slot in board.yaml, not the first SPIFFS partition.
  const esp_partition_t* slot=nullptr;
  for(auto it=esp_partition_find(ESP_PARTITION_TYPE_ANY,ESP_PARTITION_SUBTYPE_ANY,nullptr);
      it;it=esp_partition_next(it)){
    const auto* p=esp_partition_get(it);
    if(strcmp(p->label,"model"))continue;
    if(slot || p->type!=ESP_PARTITION_TYPE_DATA ||
       p->subtype!=ESP_PARTITION_SUBTYPE_DATA_SPIFFS ||
       p->encrypted || p->size<=sector || p->size%sector || p->address%sector){
      if(reason)*reason=slot ? "Multiple partitions are named model." : "The model partition must be an unencrypted, sector-aligned SPIFFS-type data slot.";
      esp_partition_iterator_release(it);
      return nullptr;
    }
    slot=p;
  }
  return slot;
}
static bool busy(){return captureAudio.load() || imageOcr::busy();}
static void reset(){expected=received=0;owner="";}
static void service(){if(expected && millis()-touched>30000)reset();}
static uint32_t word(const uint8_t* b){
  return uint32_t(b[0]) | (uint32_t(b[1])<<8) | (uint32_t(b[2])<<16) | (uint32_t(b[3])<<24);
}
static String nameOf(const uint8_t* b){
  if(word(b)<1 || word(b)>8)return "";
  String s;
  for(size_t i=4;i<36 && b[i];++i){if(b[i]<32 || b[i]>126)return "";s+=char(b[i]);}
  return s.startsWith("mn") && s.endsWith("_en")?s:String();
}
static bool directoryValid(const esp_partition_t* p,size_t size){
  uint8_t field[8];
  if(esp_partition_read(p,0,field,4)!=ESP_OK)return false;
  const uint32_t models=word(field);
  if(models<1 || models>8)return false;
  size_t cursor=4;
  for(uint32_t m=0;m<models;++m){
    if(size-cursor<36 || esp_partition_read(p,cursor+32,field,4)!=ESP_OK)return false;
    const uint32_t files=word(field);
    cursor+=36;
    if(files>(size-cursor)/40)return false;
    for(uint32_t i=0;i<files;++i,cursor+=40){
      if(esp_partition_read(p,cursor+32,field,8)!=ESP_OK)return false;
      const uint32_t offset=word(field), length=word(field+4);
      if(offset>size || length>size-offset)return false;
      if((i&255)==255)delay(1);
    }
  }
  return true;
}
static bool hashPartition(const esp_partition_t* p,size_t size,uint8_t (&actual)[32]){
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  bool ok=mbedtls_sha256_starts(&ctx,0)==0;
  for(size_t off=0;ok && off<size;off+=chunk){
    const size_t len=std::min(chunk,size-off);
    ok=esp_partition_read(p,off,buffer,len)==ESP_OK && mbedtls_sha256_update(&ctx,buffer,len)==0;
    delay(1);
  }
  ok=ok && mbedtls_sha256_finish(&ctx,actual)==0;
  mbedtls_sha256_free(&ctx);
  return ok;
}
static String hexHash(const uint8_t* hash){
  String s; char pair[3];
  for(size_t i=0;i<32;i++){snprintf(pair,sizeof pair,"%02x",unsigned(hash[i]));s+=pair;}
  return s;
}
static String panel(){
  String s="<section><h3>Voice Model Upload</h3><p>Upload writes a raw model to the dedicated model partition. This does not enable recognition.</p>";
  s+=form("/voice-model-retry")+"<button type=submit>Retry speech start</button></form>";
  const char* reason=nullptr;
  const auto* p=target(&reason);
  if(!p)return s+"<p>Upload unavailable: "+reason+"</p></section>";
  Record saved{}; uint8_t header[36]; String name;
  if(esp_partition_read(p,p->size-sector,&saved,sizeof saved)==ESP_OK && saved.magic==verified &&
     saved.size>=sizeof header && saved.size<=p->size-sector && esp_partition_read(p,0,header,sizeof header)==ESP_OK)
    name=nameOf(header);
  if(name.length()){
    s+=form("/voice-model-verify")+"<button type=submit>Verify model</button></form>";
    name.replace("&","&amp;");name.replace("<","&lt;");name.replace(">","&gt;");
    s+=String("<p>Installed model: ")+name+" — "+unsigned(saved.size)+" bytes. SHA-256: <code>"+hexHash(saved.hash)+"</code></p>";
  }else s+="<p>No verified model installed.</p>";
  String address=String("0x")+String(p->address,HEX);
  s+=String("<p>Target: model at ")+address+". Maximum upload: "+unsigned(p->size-sector)+" bytes (one sector reserved for verification metadata).</p>";
  return s+form("/voice-model-start")+R"HTML(<label>Model binary <input id=modelFile type=file accept=.bin></label>
<button id=modelUpload type=button data-address=")HTML"+address+R"HTML( data-limit=")HTML"+String(p->size-sector)+R"HTML(>Upload model</button><progress id=modelProgress max=1 value=0></progress>
<p id=modelStatus role=status></p></form></section>
<script>(()=>{
 const button=document.querySelector('#modelUpload'), input=document.querySelector('#modelFile'),
       status=document.querySelector('#modelStatus'), progress=document.querySelector('#modelProgress');
 const csrf=button.form.elements.csrf.value;
 async function post(path,body){
   const r=await fetch(path,{method:'POST',headers:{'X-OCR-Token':csrf},body,redirect:'error',signal:AbortSignal.timeout(15000)});
   if(!r.ok)throw new Error(await r.text());
 }
 // SHA-256 fallback for plain HTTP on a local network.
 async function digest(b){
   const hex=x=>x.toString(16).padStart(2,'0');
   if(globalThis.crypto?.subtle)return Array.from(new Uint8Array(await crypto.subtle.digest('SHA-256',b)),hex).join('');
   const h=[],k=[],w=new Int32Array(64), r=(x,n)=>(x>>>n)|(x<<(32-n));
   for(let p=2;k.length<64;p++){
     let prime=true;for(let d=2;d*d<=p;d++)if(p%d===0){prime=false;break;}
     if(prime){if(h.length<8)h.push((Math.sqrt(p)%1*4294967296)|0);k.push((Math.cbrt(p)%1*4294967296)|0);}
   }
   const end=Math.ceil((b.length+9)/64)*64, bits=b.length*8;
   for(let off=0;off<end;off+=64){
     for(let j=0;j<64;j++){
       if(j<16){let x=0;for(let z=0;z<4;z++){const i=off+4*j+z;x=(x<<8)|(i<b.length?b[i]:i===b.length?128:i>=end-4?(bits>>>(8*(end-1-i)))&255:0);}w[j]=x;}
       else{const a=w[j-15],v=w[j-2];w[j]=w[j-16]+(r(a,7)^r(a,18)^(a>>>3))+w[j-7]+(r(v,17)^r(v,19)^(v>>>10));}
     }
     let [a,c,d,e,f,g,l,m]=h;
     for(let j=0;j<64;j++){
       const t=(m+(r(f,6)^r(f,11)^r(f,25))+((f&g)^(~f&l))+k[j]+w[j])|0;
       const u=(r(a,2)^r(a,13)^r(a,22))+((a&c)^(a&d)^(c&d));
       m=l;l=g;g=f;f=(e+t)|0;e=d;d=c;c=a;a=(t+u)|0;
     }
     [a,c,d,e,f,g,l,m].forEach((x,i)=>h[i]=(h[i]+x)|0);
     if(off && off%65536===0)await new Promise(resolve=>setTimeout(resolve,0));
   }
   return h.map(x=>(x>>>0).toString(16).padStart(8,'0')).join('');
 }
 button.onclick=async()=>{
   const f=input.files[0];
   if(!f || !f.size){status.textContent='Choose a nonempty .bin file.';return;}
   if(f.size<36 || f.size>Number(button.dataset.limit)){status.textContent="Model size is outside the allowed range.";return;}
   button.disabled=true;progress.value=0;status.textContent='Uploading…';
   try{
     const bytes=new Uint8Array(await f.arrayBuffer());
     const sha=await digest(bytes);
     if(!confirm(`Replace the model at ${button.dataset.address} with ${f.name} (${f.size} bytes)?\nSHA-256: ${sha}`)){status.textContent='Upload cancelled.';return;}
     await post('/voice-model-start',new URLSearchParams({csrf,size:f.size,sha}));
     for(let offset=0;offset<f.size;offset+=8192){
       const end=Math.min(offset+8192,f.size), data=new FormData();
       data.append('csrf',csrf);data.append('model',f.slice(offset,end),String(offset));
       await post('/voice-model-slice',data);progress.value=end/f.size;
     }
     location.reload();
   }catch(e){status.textContent='Upload failed: '+e.message+' If interrupted, wait 30 seconds before retrying.';}
   finally{button.disabled=false;}
 };
})()</script>)HTML";
}
static void routes(){
  web.on("/voice-model-verify",HTTP_POST,[]{
    if(!authorized(true))return;
    service();
    if(expected || busy()){web.send(409,"text/plain","Model upload, push-to-talk or OCR is active.");return;}
    const auto* p=target();
    Record saved{};
    if(!p || esp_partition_read(p,p->size-sector,&saved,sizeof saved)!=ESP_OK ||
       saved.magic!=verified || saved.size<36 || saved.size>p->size-sector){
      web.send(409,"text/plain","No verified model record found.");return;
    }
    uint8_t actual[32];
    if(!hashPartition(p,saved.size,actual)){web.send(500,"text/plain","Could not hash the installed model.");return;}
    if(memcmp(actual,saved.hash,sizeof actual)){web.send(422,"text/plain","Model verification failed: SHA-256 mismatch.");return;}
    web.send(200,"text/plain",String("Model verified: SHA-256 matches the saved record.\n")+hexHash(actual));
  });
  web.on("/voice-model-retry",HTTP_POST,[]{
    if(!authorized(true))return;
    service();
    if(expected || busy()){web.send(409,"text/plain","Model upload, push-to-talk or OCR is active.");return;}
    if(store.putUChar("speechBoot",0)!=1){web.send(500,"text/plain","Could not clear the speech boot guard.");return;}
    web.send(200,"text/plain","Restarting to retry speech startup.");
    delay(250);
    ESP.restart();
  });
  web.on("/voice-model-start",HTTP_POST,[]{
    if(!authorized(true))return;
    service();
    const auto* p=target();
    if(!p){web.send(507,"text/plain","No eligible model partition.");return;}
    if(speech::mapped){web.send(409,"text/plain","Model is in use. Restart with push-to-talk disabled to update it.");return;}
    if(expected || busy()){web.send(409,"text/plain","Model upload, push-to-talk or OCR is active.");return;}
    const String size=web.arg("size"), sha=web.arg("sha");
    const long n=size.toInt();
    if(n<36 || size!=String(n)){web.send(400,"text/plain","Invalid model size.");return;}
    if(size_t(n)>p->size-sector){web.send(413,"text/plain","Model exceeds usable partition space.");return;}
    if(sha.length()!=64){web.send(400,"text/plain","Invalid SHA-256.");return;}
    Record proposed{};
    for(size_t i=0;i<64;i++){
      const char c=sha[i];
      int v=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;
      if(v<0){web.send(400,"text/plain","Invalid SHA-256.");return;}
      proposed.hash[i/2]=(proposed.hash[i/2]<<4)|v;
    }
    proposed.magic=verified;proposed.size=n;record=proposed;
    expected=n;received=0;owner=session;touched=millis();web.send(204);
  });
  web.on("/voice-model-slice",HTTP_POST,[]{
    if(!authorized(true) || !imageAllowed())return;
    if(error){web.send(400,"text/plain",error);return;}
    const auto* p=target();
    if(!p || !accepted || !expected || owner!=session || requestBytes!=std::min(chunk,expected-received)){
      web.send(409,"text/plain","Invalid model chunk.");return;
    }
    if(busy()){reset();web.send(409,"text/plain","Push-to-talk or OCR is active.");return;}
    if(!received){
      if(!nameOf(buffer).length()){reset();web.send(400,"text/plain","Expected 1 to 8 models, with a printable first name starting with mn and ending in _en. Nothing erased.");return;}
      if(esp_partition_erase_range(p,p->size-sector,sector)!=ESP_OK){reset();web.send(507,"text/plain","Could not invalidate previous model.");return;}
    }
    const size_t eraseBytes=(requestBytes+sector-1)/sector*sector;
    if(busy() || esp_partition_erase_range(p,received,eraseBytes)!=ESP_OK || busy() ||
       esp_partition_write(p,received,buffer,requestBytes)!=ESP_OK){reset();web.send(507,"text/plain","Model write interrupted or failed. Model not installed.");return;}
    received+=requestBytes;touched=millis();
    if(received==expected){
      uint8_t actual[32];
      const bool ok=hashPartition(p,expected,actual);
      const bool validDirectory=ok && !memcmp(actual,record.hash,32) && directoryValid(p,expected);
      reset();
      if(!ok){web.send(500,"text/plain","Could not verify flash contents. Model not installed.");return;}
      if(memcmp(actual,record.hash,32)){web.send(422,"text/plain","SHA-256 mismatch. Model not installed.");return;}
      if(!validDirectory){web.send(422,"text/plain","Invalid model directory or file range. Model not installed.");return;}
      if(busy() || esp_partition_write(p,p->size-sector,&record,sizeof record)!=ESP_OK){
        web.send(507,"text/plain","Could not commit verification metadata. Model not installed.");return;
      }
      if(store.putUChar("speechBoot",0)!=1){
        web.send(500,"text/plain","Model verified and installed, but the speech boot guard could not be cleared.");return;
      }
    }
    web.send(204);
  },[]{
    HTTPUpload& u=web.upload();
    if(u.status==UPLOAD_FILE_START){
      service();requestBytes=0;error=nullptr;
      accepted=expected && owner==session && imageAllowed() && u.name=="model" && u.filename==String(received);
    }else if(accepted && u.status==UPLOAD_FILE_WRITE){
      if(u.currentSize>chunk-requestBytes || u.currentSize>expected-received-requestBytes){
        accepted=false;error="Model chunk exceeds declared size.";reset();return;
      }
      memcpy(buffer+requestBytes,u.buf,u.currentSize);requestBytes+=u.currentSize;touched=millis();
    }else if(u.status==UPLOAD_FILE_ABORTED){if(accepted)reset();accepted=false;}
  });
}
}
