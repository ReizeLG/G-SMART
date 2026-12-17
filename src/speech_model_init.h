#pragma once
namespace speech {
static uint32_t le(const uint8_t* p){return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);}
static bool read(const esp_partition_t* p,size_t at,void* data,size_t len){return esp_partition_read(p,at,data,len)==ESP_OK;}
static void begin(){
  if(!voiceEnabled){status="Recognition disabled. Enable push-to-talk and restart to load the model.";return;}
  const char* stage="partition check";
  auto enter=[&](const char* name){stage=name;Serial.printf("speech: %s begin\n",stage);};
  auto done=[&](){Serial.printf("speech: %s OK\n",stage);};
  auto fail=[&](const char* why){status=why;Serial.printf("speech: %s failed: %s\n",stage,status);};
  enter(stage);
  const auto* p=voiceModel::target();
  voiceModel::Record r{};
  uint8_t h[40];
  if(!p || !read(p,p->size-voiceModel::sector,&r,sizeof r) || r.magic!=voiceModel::verified ||
     r.size<80 || r.size>p->size-voiceModel::sector || !read(p,0,h,sizeof h)){fail("No verified model installed.");return;}
  const String name=voiceModel::nameOf(h);
  if(!name.startsWith("mn")){fail("Not a MultiNet model.");return;}
  const uint32_t count=le(h+36);
  if(!count || count>64 || 40+40*count>r.size){fail("Invalid model directory.");return;}
  for(uint32_t i=0;i<count;++i){
    if(!read(p,40+40*i,h,sizeof h)){fail("Could not read model directory.");return;}
    const uint32_t at=le(h+32),len=le(h+36);
    if(at<40+40*count || at>r.size || !len || len>r.size-at){fail("Invalid model data range.");return;}
  }
  done();
  enter("init");
  auto* models=esp_srmodel_init("model");
  if(!models){fail("ESP-SR model init failed.");return;}
  mapped=true;
  done();
  enter("filter");
  char prefix[]="mn";
  char language[]="_en";
  auto* selected=esp_srmodel_filter(models,prefix,language);
  if(!selected || !*selected || name!=selected){fail("Verified English MultiNet model not found.");return;}
  done();
  enter("handle");
  engine=esp_mn_handle_from_name(selected);
  if(!engine || !engine->create || !engine->get_samp_chunksize || !engine->destroy ||
     !engine->set_speech_commands || !engine->detect || !engine->clean || !engine->get_results){
    fail("MultiNet interface unavailable.");return;
  }
  done();
  enter("create");
  auto memory=[](const char* when){
    Serial.printf("speech: %s create: internal free=%u bytes, internal largest=%u bytes, PSRAM free=%u bytes\n",
      when,unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
      unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
      unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    Serial.flush();
  };
  memory("before");
  model=engine->create(selected,3000);
  memory("after");
  if(!model){fail("MultiNet could not open the model.");return;}
  auto destroy=[](){engine->destroy(model);model=nullptr;};
  const int length=engine->get_samp_chunksize(model);
  if(length<=0 || length>1024){fail("Invalid MultiNet audio chunk size.");destroy();return;}
  done();
  enter("commands");
  if(esp_mn_commands_alloc(engine,model)!=ESP_OK){fail("MultiNet command allocation failed.");destroy();return;}
  for(int i=0;i<5;++i)phrases[i]=defaults[i];
  const String packed=store.getString("srPhrases", "");
  int start=0;
  for(int i=0;i<5;++i){
    const int end=packed.indexOf('|',start);
    if(end<=start)break;
    phrases[i]=packed.substring(start,end);
    phrases[i].toLowerCase();
    start=end+1;
  }
  if(!configure()){
    fail("MultiNet rejected command phrases.");
    esp_mn_commands_free();destroy();return;
  }
  done();
  lock=xSemaphoreCreateMutex();
  if(!lock){fail("Not enough memory to start recognition.");esp_mn_commands_free();destroy();return;}
  status="MultiNet loaded. Stop listening after saying a command.";
  Serial.println(status);
}
}
