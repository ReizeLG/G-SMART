#pragma once
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
namespace speech {
static const esp_mn_iface_t* engine=nullptr;
static model_iface_data_t* model=nullptr;
static std::atomic<int> result{0};
static SemaphoreHandle_t lock=nullptr;
static bool mapped=false;
static const char* status="No compatible verified model loaded.";
static const char* const defaults[]={"show document","pause scrolling","resume scrolling","brighter","dimmer"};
static String phrases[5];
static bool configure(){
  if(esp_mn_commands_clear()!=ESP_OK)return false;
  for(int i=0;i<5;++i){
    String upper=phrases[i];
    upper.toUpperCase();
    if(!upper.length() || upper.length()>48)return false;
    for(char c:upper)if(c!=' ' && (c<'A' || c>'Z'))return false;
    if(esp_mn_commands_add(i+1,upper.c_str())!=ESP_OK){
      Serial.printf("speech: add rejected '%s'\n",upper.c_str());
      return false;
    }
  }
  const auto* errors=esp_mn_commands_update();
  if(!errors)return true;
  for(int i=0;i<errors->num;++i){
    const auto* phrase=errors->phrases[i];
    if(phrase && phrase->string)Serial.printf("speech: update rejected '%s'\n",phrase->string);
  }
  return false;
}
static int recognize(const uint16_t* samples,size_t n,float& confidence){
  if(!model || !n)return 0;
  const int length=engine->get_samp_chunksize(model);
  if(length<=0 || length>1024)return 0;
  int16_t pcm[1024];
  int32_t dc=0;
  for(size_t i=0;i<n;++i)dc+=samples[i];
  dc/=n;
  engine->clean(model);
  for(size_t offset=0;offset<n;offset+=length){
    for(int i=0;i<length;++i)pcm[i]=offset+i<n?(int(samples[offset+i])-dc)*8:0;
    const auto state=engine->detect(model,pcm);
    if(state==ESP_MN_STATE_DETECTED){
      const auto* r=engine->get_results(model);
      if(!r || r->num<=0)return 0;
      confidence=r->prob[0];
      return r->command_id[0];
    }
    if(state==ESP_MN_STATE_TIMEOUT)break;
    vTaskDelay(1);
  }
  return 0;
}
}
