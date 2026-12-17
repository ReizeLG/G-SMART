#pragma once
// Included after the dashboard's WebServer and authentication helpers.
static bool imageAllowed(){
  return session.length() && millis()-lastUse<1800000UL &&
    web.header("Cookie")=="sid="+session && web.header("X-OCR-Token")==session;
}
static void setupImageWeb(){
  using namespace imageOcr;
  ocrSpi::idle();
  const auto* p=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_SPIFFS,"spiffs");
  Serial.printf("ESP32 storage: spiffs partition=%u bytes; required more than %u bytes\n",
    p?unsigned(p->size):0,unsigned(limit));
  if(p && p->size>limit){
    mounted=LittleFS.begin(false, "/littlefs", 10, "spiffs");
    Serial.printf("ESP32 storage: initial LittleFS mount %s\n",mounted?"succeeded":"failed");
    if(!mounted){
      // Recovery is authorized only for the spiffs partition selected above.
      const bool formatted=LittleFS.format();
      Serial.printf("ESP32 storage: spiffs format %s\n",formatted?"succeeded":"failed");
      mounted=LittleFS.begin(false, "/littlefs", 10, "spiffs");
      Serial.printf("ESP32 storage: LittleFS remount %s\n",mounted?"succeeded":"failed");
    }
  } else Serial.println("ESP32 storage: missing or undersized filesystem partition");
  Serial.printf("ESP32 storage: mounted=%d total=%u used=%u free=%u bytes\n",int(mounted),
    mounted?unsigned(LittleFS.totalBytes()):0,mounted?unsigned(LittleFS.usedBytes()):0,unsigned(freeBytes()));
  web.on("/image-start",HTTP_POST,[]{
    if(!imageAllowed()){web.send(403,"text/plain","Sign in again.");return;}
    if(busy() || pending){web.send(409,"text/plain","UART busy or cooling down; wait and retry.");return;}
    long size=web.arg("size").toInt();
    if(size<=0 || size>long(limit) || web.arg("size")!=String(size)){finish(Failed,"err size");web.send(400,"text/plain",status);return;}
    const String lang=web.arg("lang");
    const String type=web.arg("type");
    if(type.length() && type!="docx" && type!="pptx" && type!="pdf"){finish(Failed,"err type — choose DOCX, PPTX or PDF.");web.send(400,"text/plain",status);return;}
    if(!type.length() && lang!="eng" && lang!="fil" && lang!="fil+eng"){
      web.send(400,"text/plain","ESP32: err lang — choose English, Filipino, or Taglish.");return;
    }
    useSpi=web.arg("transfer")=="spi";
    language=lang; docType=type;
    total=size; received=sent=used=pos=0; result=""; line=""; lineOverflow=false;
    const char* failure=nullptr;
    if(!mounted) failure="LittleFS not mounted; see USB serial startup log";
    else if(LittleFS.exists(textPath) && !LittleFS.remove(textPath)) failure="delete previous text result";
    else if(LittleFS.exists(path) && !LittleFS.remove(path)) failure="delete previous upload";
    else if(freeBytes()<total) failure="insufficient free space";
    else if(!(file=LittleFS.open(path,"w"))) failure="open upload for writing";
    if(failure){storageFail(failure);web.send(507,"text/plain",status);return;}
    md5.begin(); change(Upload,docType.length()?"Receiving document...":"Receiving image..."); web.send(204);
  });
  web.on("/image-slice",HTTP_POST,[]{
    if(!imageAllowed()){web.send(403,"text/plain","Sign in again.");return;}
    if(!accepted || !requestBytes || phase!=Upload){web.send(phase==Failed && status.startsWith("ESP32 storage:")?507:409,"text/plain",phase==Failed?status:"Invalid upload slice.");return;}
    if(received==total){
      file.close(); md5.calculate(); digest=md5.toString(); file=LittleFS.open(path,"r");
      if(!file || file.size()!=total){storageFail(file?"saved file size mismatch":"reopen upload for reading",file?file.size():0);web.send(507,"text/plain",status);return;}
      change(Drain,useSpi?"Starting SPI transfer...":"Starting UART transfer...");
    }
    web.send(204);
  },[]{
    HTTPUpload& u=web.upload();
    if(u.status==UPLOAD_FILE_START){
      requestBytes=0;
      accepted=imageAllowed() && phase==Upload && u.name=="image" && u.filename==String(received);
    } else if(accepted && phase==Upload && u.status==UPLOAD_FILE_WRITE){
      if(u.currentSize>slice-requestBytes || u.currentSize>total-received){finish(Failed,"err size");return;}
      const size_t written=file.write(u.buf,u.currentSize);
      if(written!=u.currentSize){storageFail("short write",received+written);return;}
      md5.add(u.buf,u.currentSize); requestBytes+=u.currentSize; received+=u.currentSize; since=millis();
    } else if(accepted && phase==Upload && u.status==UPLOAD_FILE_ABORTED) finish(Failed,"Upload interrupted.");
  });
  web.on("/image-status",HTTP_GET,[]{
    if(!authorized())return;
    web.sendHeader("Cache-Control","no-store");
    web.sendHeader("X-OCR-State",busy()?"busy":phase==Done?"done":phase==Failed?"failed":"idle");
    web.send(200,"text/plain; charset=utf-8",phase==Upload?"Received "+String(received)+" / "+String(total)+" bytes":cooling()?status+" Retry in "+String((12000UL-(millis()-since)+999)/1000)+" s.":status);
  });
  web.on("/image-result",HTTP_GET,[]{
    if(!authorized())return;
    web.sendHeader("Cache-Control","no-store");
    if(phase!=Done){web.send(409,"text/plain","No completed result.");return;}
    if(docType.length()){
      File text=LittleFS.open(textPath,"r");
      if(!text){web.send(500,"text/plain","Cannot read saved document text.");return;}
      web.streamFile(text,"text/plain; charset=utf-8");
    } else web.send(200,"text/plain; charset=utf-8",result);
  });
}
static String imagePanel(bool editing=false){
  String panel;
  if(!editing)panel=String("<section><style>#imageOcr .ocrUploadRow{display:flex;align-items:center;gap:.5rem}#imageOcr progress{width:8rem;min-width:0}#imageOcr progress[hidden]{display:none}</style><h2>Image OCR &amp; Documents</h2><div id=imageOcr data-token=\"")+session+R"HTML("><label>Select a file (DOCX, PPTX, PDF)<input type=file accept="image/*,.docx,.pptx,.pdf"></label><div class=ocrUploadRow><button type=button>Upload and read</button><progress hidden max=1 value=0 aria-label="Browser upload progress"></progress></div><details><summary>Advanced settings</summary><label>Language<select disabled><option value="eng" selected>English</option><option value="fil">Filipino</option><option value="fil+eng">Taglish</option></select></label><label>Transfer: <select id=ocrTransfer><option value=uart selected>UART</option><option value=spi>SPI</option></select></label></details><p role=status></p><p id=pdfNotice role=status hidden></p><a href=/text-editor>Open Text Editor</a></div></section>)HTML";
  if(editing)panel+=String("<section id=ocrEditor data-token=\"")+session+R"HTML("><h2>Text Editor</h2>
<label>Open a plain-text file<input type=file id=editFile accept=".txt,text/plain"></label><button id=editNew>New text</button>
<p>Send up to 1,000 printable ASCII characters. Line breaks and tabs become spaces. The matrix displays letters, digits, spaces, and ! . - ? :; other punctuation appears blank.</p>
<div id=editWorkspace hidden>
<style>
#ocrEditor .tools{display:flex;flex-wrap:wrap;align-items:center;gap:.35rem;margin:.45rem 0}
#ocrEditor :is(button,input,select){margin:0;padding:.35rem;max-width:100%}
#ocrEditor input{width:10rem}#ocrEditor input[type=checkbox]{width:auto}
#ocrEditor button{overflow-wrap:anywhere}#ocrEditor [aria-current=true]{outline:2px solid var(--accent)}
#ocrEditor textarea{display:block;width:100%;resize:vertical;font:16px monospace;padding:.45rem;background:var(--bg);color:var(--ink)}
#ocrEditor textarea[hidden]{display:none}
</style>
<div class=tools id=editTabs aria-label="Result tabs"></div>
<div class=tools><button data-e=close>Close tab</button><button data-e=revert>Revert to original</button><button data-e=undo>Undo</button><button data-e=redo>Redo</button><button data-e=smaller aria-label="Smaller font">A-</button><button data-e=larger aria-label="Larger font">A+</button><label><input id=editWrap type=checkbox checked> Wrap</label></div>
<div class=tools><input id=editFind placeholder=Find aria-label="Find text"><input id=editReplace placeholder=Replace aria-label="Replacement text"><label><input id=editCase type=checkbox> Case-sensitive</label><button data-e=find>Find next</button><button data-e=replace>Replace</button><button data-e=all>Replace all</button><output id=editMatches></output></div>
<div class=tools><select id=editClean aria-label="Clean-up action"><option value=join>Join broken lines</option><option value=spaces>Remove extra spaces</option><option value=blank>Remove blank lines</option><option value=hyphen>Fix hyphenated line breaks</option><option value=upper>UPPER</option><option value=lower>lower</option><option value=title>Title</option></select><button data-e=clean>Clean selection or all</button></div>
<div id=editFields></div><p id=editCounts></p>
<div class=tools><button data-e=send>Send to LED Matrix</button><button data-e=copy>Copy all</button><button data-e=txt>Download all .txt</button><button data-e=md>Download all .md</button><button data-e=clear>Clear saved drafts</button></div>
</div><p>Drafts are limited to this browser and device.</p><p id=editStatus role=status></p></section>
<script>(()=>{
const $=id=>document.getElementById(id), editor=$('ocrEditor'), tabs=$('editTabs'), find=$('editFind'), replacement=$('editReplace'), sensitive=$('editCase'), msg=$('editStatus');
const prefix='ocr-draft-v1:', results=[];
let active,font=16,timer;
const dirty=t=>t.box.value!==t.saved;
const pattern=()=>find.value?new RegExp(find.value.replace(/[.*+?^${}()|[\]\\]/g,'\\$&'),sensitive.checked?'gu':'giu'):null;
function counts(){
  if(!active)return;
  const text=active.box.value,re=pattern();let chars=0,words=0,lines=1,matches=0;
  for(const c of text){chars++;if(c==='\n')lines++;}
  for(const m of text.matchAll(/\S+/gu))words++;
  if(re)for(const m of text.matchAll(re))matches++;
  $('editCounts').textContent=`${chars} characters · ${words} words · ${text?lines:0} lines`;
  $('editMatches').textContent=`${matches} matches`;
}
function store(t){
  if(!t.pending)return;
  t.pending=false;
  try{if(t.box.value===t.original)localStorage.removeItem(t.key);
    else localStorage.setItem(t.key,JSON.stringify({name:t.name,original:t.original,text:t.box.value}));
  }catch(e){msg.textContent='Draft could not be saved: browser storage is full or unavailable.';}
}
function schedule(){clearTimeout(timer);timer=setTimeout(()=>{counts();results.forEach(store);},500);}
function show(t){
  active=t;$('editWorkspace').hidden=!t;
  for(const item of results){item.box.hidden=item!==t;item.tab.setAttribute('aria-current',item===t);}
  if(t){t.box.style.fontSize=font+'px';t.box.wrap=$('editWrap').checked?'soft':'off';}
  counts();
}
function addResult(name,text,key,draft){
  const box=document.createElement('textarea'),tab=document.createElement('button');
  box.rows=10;box.setAttribute('aria-label','Extracted text: '+name);box.value=text;
  const original=box.value;tab.textContent=name;
  const t={name,original,box,tab,key:key||prefix+Date.now()+'-'+Math.random(),saved:original};
  if(typeof draft==='string')box.value=draft;
  box.oninput=()=>{t.pending=true;schedule();};tab.onclick=()=>show(t);
  results.push(t);tabs.append(tab);$('editFields').append(box);show(t);
}
try{for(let i=0;i<localStorage.length;i++){
  const key=localStorage.key(i);if(!key?.startsWith(prefix))continue;
  try{const d=JSON.parse(localStorage.getItem(key));if(typeof d.name==='string'&&typeof d.original==='string'&&typeof d.text==='string')addResult(d.name,d.original,key,d.text);}catch(e){}
}}catch(e){}
window.addEventListener('beforeunload',e=>{results.forEach(store);if(results.some(dirty)){e.preventDefault();e.returnValue='';}});
find.oninput=sensitive.onchange=schedule;
$('editWrap').onchange=()=>show(active);
$('editNew').onclick=()=>{addResult('New text.txt','');active.box.focus();};
$('editFile').onchange=async e=>{
  const file=e.target.files[0];e.target.value='';if(!file)return;
  try{if(!/\.txt$/i.test(file.name)||file.size>1048576)throw Error('Choose a .txt file up to 1 MiB.');addResult(file.name,await file.text());}
  catch(err){msg.textContent=err.message;}
};
const punctuation={'!':[0,0,0x5f,0,0],'.':[0,0,0x40,0,0],
  '-':[8,8,8,8,8],'?':[2,1,0x51,9,6],':':[0,0,0x24,0,0]};
const hasPunctuation=c=>Object.prototype.hasOwnProperty.call(punctuation,c);
const visibleGlyph=c=>/[A-Za-z0-9]/.test(c)||hasPunctuation(c);
function encode(text){
    // Original matrix font: five vertical bytes per glyph, bit 0 at the top.
    const upperDigits=[[0x7e,0x11,0x11,0x11,0x7e],
      [0x7f,0x49,0x49,0x49,0x36],
      [0x3e,0x41,0x41,0x41,0x22],
      [0x7f,0x41,0x41,0x22,0x1c],
      [0x7f,0x49,0x49,0x49,0x41],
      [0x7f,0x09,0x09,0x09,0x01],
      [0x3e,0x41,0x49,0x49,0x7a],
      [0x7f,0x08,0x08,0x08,0x7f],
      [0,0x41,0x7f,0x41,0],
      [0x20,0x40,0x41,0x3f,0x01],
      [0x7f,0x08,0x14,0x22,0x41],
      [0x7f,0x40,0x40,0x40,0x40],
      [0x7f,0x02,0x0c,0x02,0x7f],
      [0x7f,0x04,0x08,0x10,0x7f],
      [0x3e,0x41,0x41,0x41,0x3e],
      [0x7f,0x09,0x09,0x09,0x06],
      [0x3e,0x41,0x51,0x21,0x5e],
      [0x7f,0x09,0x19,0x29,0x46],
      [0x46,0x49,0x49,0x49,0x31],
      [0x01,0x01,0x7f,0x01,0x01],
      [0x3f,0x40,0x40,0x40,0x3f],
      [0x1f,0x20,0x40,0x20,0x1f],
      [0x3f,0x40,0x38,0x40,0x3f],
      [0x63,0x14,0x08,0x14,0x63],
      [0x07,0x08,0x70,0x08,0x07],
      [0x61,0x51,0x49,0x45,0x43],
      [0x3e,0x51,0x49,0x45,0x3e],
      [0,0x42,0x7f,0x40,0],
      [0x62,0x51,0x49,0x49,0x46],
      [0x22,0x41,0x49,0x49,0x36],
      [0x18,0x14,0x12,0x7f,0x10],
      [0x27,0x45,0x45,0x45,0x39],
      [0x3c,0x4a,0x49,0x49,0x30],
      [0x01,0x71,0x09,0x05,0x03],
      [0x36,0x49,0x49,0x49,0x36],
      [0x06,0x49,0x49,0x29,0x1e]];
    const lower=[[0x20,0x54,0x54,0x54,0x78],
      [0x7f,0x48,0x44,0x44,0x38],
      [0x38,0x44,0x44,0x44,0x20],
      [0x38,0x44,0x44,0x48,0x7f],
      [0x38,0x54,0x54,0x54,0x18],
      [0x08,0x7e,0x09,0x01,0x02],
      [0x18,0xa4,0xa4,0xa4,0x7c],
      [0x7f,0x08,0x04,0x04,0x78],
      [0,0x44,0x7d,0x40,0],
      [0x40,0x80,0x84,0x7d,0],
      [0x7f,0x10,0x28,0x44,0],
      [0,0x41,0x7f,0x40,0],
      [0x7c,0x04,0x18,0x04,0x78],
      [0x7c,0x08,0x04,0x04,0x78],
      [0x38,0x44,0x44,0x44,0x38],
      [0xfc,0x24,0x24,0x24,0x18],
      [0x18,0x24,0x24,0x28,0xfc],
      [0x7c,0x08,0x04,0x04,0x08],
      [0x48,0x54,0x54,0x54,0x20],
      [0x04,0x3f,0x44,0x40,0x20],
      [0x3c,0x40,0x40,0x20,0x7c],
      [0x1c,0x20,0x40,0x20,0x1c],
      [0x3c,0x40,0x30,0x40,0x3c],
      [0x44,0x28,0x10,0x28,0x44],
      [0x1c,0xa0,0xa0,0xa0,0x7c],
      [0x44,0x64,0x54,0x4c,0x44]];
    const blank=[0,0,0,0,0];
    const cols=[];
    for(const c of text){
      const code=c.charCodeAt(0);
      const glyph=code>=97&&code<=122?lower[code-97]:
        code>=65&&code<=90?upperDigits[code-65]:
        code>=48&&code<=57?upperDigits[26+code-48]:(hasPunctuation(c)?punctuation[c]:blank);
      cols.push(...glyph,0);
    }
    return cols.map(v=>v.toString(16).padStart(2,'0')).join('');
}
function change(box,start,end,text){
  if(box.value.slice(start,end)===text)return;
  box.focus();box.setSelectionRange(start,end);
  // Native editing commands preserve the textarea undo stack.
  if(text)document.execCommand('insertText',false,text);else document.execCommand('delete');
  box.dispatchEvent(new Event('input'));
}
function findNext(box,re){
  if(!re)return;
  re.lastIndex=box.selectionEnd;
  let hit=re.exec(box.value);if(!hit)hit=re.exec(box.value);
  if(hit){box.focus();box.setSelectionRange(hit.index,hit.index+hit[0].length);}
}
const clean={join:s=>s.replace(/[^\S\n]*\n[^\S\n]*/g,'\n').split(/(\n{2,}|^--- Page \d+ ---$)/m).map((p,i)=>i%2?p:p.replace(/(?<=\S)\n(?=\S)/g,' ')).join(''),
 spaces:s=>s.replace(/[^\S\n]{2,}/g,' ').replace(/[^\S\n]+$/gm,''),blank:s=>s.split('\n').filter(l=>l.trim()).join('\n'),
 hyphen:s=>s.replace(/(\p{L}|\p{M})-[ \t]*\n[ \t]*(?=\p{L})/gu,'$1'),upper:s=>s.toUpperCase(),lower:s=>s.toLowerCase(),title:s=>s.toLowerCase().replace(/\p{L}[\p{L}\p{M}]*/gu,w=>w.replace(/^\p{L}/u,c=>c.toUpperCase()))};
editor.onclick=async e=>{
  const action=e.target.dataset.e,t=active;if(!action||!t)return;
  const b=t.box,start=b.selectionStart,end=b.selectionEnd,text=b.value;
  msg.textContent='';
  switch(action){
    case 'send':{
      const value=text.replace(/\r\n|[\r\n\t]/g,' ');
      if(value.length>1000||/[^ -~]/.test(value)||![...value].some(visibleGlyph)){
        msg.textContent='Use up to 1,000 printable ASCII characters, including at least one supported visible character.';break;
      }
      if([...value].some(c=>c!==' '&&!visibleGlyph(c))&&!confirm('Some punctuation will appear blank. Send anyway?'))break;
      const button=e.target;button.disabled=true;
      try{
        const body=new URLSearchParams({csrf:editor.dataset.token,editor:'1',async:'1',columns:encode(value)});
        const r=await fetch('/document',{method:'POST',body});
        if(r.status!==204)throw Error();
        msg.textContent='Sent. The matrix is now in Document Read Mode.';
      }catch(e){msg.textContent='Could not send text. Check your connection and sign-in, then try again.';}
      finally{button.disabled=false;}break;
    }
    case 'close':
      if(text!==t.original&&!confirm('Close this edited result and remove its draft?'))return;
      try{localStorage.removeItem(t.key);}catch(e){}
      results.splice(results.indexOf(t),1);t.tab.remove();b.remove();show(results.at(-1));break;
    case 'clear':
      try{for(let i=localStorage.length-1;i>=0;i--){const k=localStorage.key(i);if(k?.startsWith(prefix))localStorage.removeItem(k);}results.forEach(r=>r.pending=false);msg.textContent='Saved drafts cleared. Open edits were kept.';}
      catch(e){msg.textContent='Browser storage is unavailable.';}break;
    case 'revert':if(text!==t.original&&confirm('Discard edits and restore the original?'))change(b,0,text.length,t.original);break;
    case 'undo':case 'redo':b.focus();document.execCommand(action);b.dispatchEvent(new Event('input'));break;
    case 'smaller':case 'larger':font=Math.max(12,Math.min(32,font+(action==='larger'?2:-2)));show(t);break;
    case 'find':findNext(b,pattern());break;
    case 'replace':{
      const selected=text.slice(start,end),re=pattern();
      if(re&&selected&&re.exec(selected)?.[0]===selected)change(b,start,end,replacement.value);
      else findNext(b,pattern());break;
    }
    case 'all':{const re=pattern();if(re)change(b,0,text.length,text.replace(re,()=>replacement.value));break;}
    case 'clean':{
      const a=start===end?0:start,z=start===end?text.length:end;
      change(b,a,z,clean[$('editClean').value](text.slice(a,z)));break;
    }
    case 'copy':
      try{await navigator.clipboard.writeText(text);msg.textContent='Copied.';}
      catch(e){b.focus();b.select();let ok=false;try{ok=document.execCommand('copy');}catch(e){}msg.textContent=ok?'Copied.':'Text selected. Use your browser’s Copy command.';}break;
    case 'txt':case 'md':{
      const url=URL.createObjectURL(new Blob([text],{type:action==='md'?'text/markdown;charset=utf-8':'text/plain;charset=utf-8'}));
      const a=document.createElement('a');a.href=url;a.download=t.name.replace(/\.[^.]+$/,'')+'-edited.'+action;a.click();
      t.saved=text;setTimeout(()=>URL.revokeObjectURL(url),1000);break;
    }
  }
};
})();</script>)HTML";
  else panel+=R"HTML(<script>(()=>{
const root=document.querySelector('#imageOcr'), input=root.querySelector('input'), button=root.querySelector('button'), language=root.querySelector('select'), progress=root.querySelector('progress'), status=root.querySelector('p');
const transfer=root.querySelector('#ocrTransfer'), notice=root.querySelector('#pdfNotice');
const scanned='(no text found - this PDF may be scanned images)';
let uploading=false,polling=false,displayed=false,busy=false,resultName='Extracted text';
const docType=()=>input.files[0]?.name.match(/\.(docx|pptx|pdf)$/i)?.[1].toLowerCase()||'';
const updateControls=()=>{progress.hidden=!uploading;button.disabled=transfer.disabled=uploading||busy;language.closest('label').hidden=docType()==='pdf';language.disabled=uploading||busy||!!docType();};
input.onchange=updateControls;
let savedResult=false;
async function request(url,options){
  const r=await fetch(url,{cache:'no-store',redirect:'error',...options});
  if(!r.ok)throw Error(await r.text());return r;
}
async function poll(){
  if(uploading||polling)return;polling=true;
  try{
    const r=await request('/image-status'), state=r.headers.get('X-OCR-State'), text=await r.text();
    if(uploading)return;
    if(!savedResult||state!=='done')status.textContent=text;busy=state==='busy';updateControls();
    if(state==='done'&&!displayed){const response=await request('/image-result');
      const text=new TextDecoder('utf-8',{ignoreBOM:true}).decode(await response.arrayBuffer());
      if(!uploading){notice.hidden=text.trim()!==scanned;notice.textContent=notice.hidden?'':scanned;if(!savedResult){
        try{localStorage.setItem('ocr-draft-v1:'+Date.now()+'-'+Math.random(),JSON.stringify({name:resultName,original:text,text}));status.textContent='Result ready. Open Text Editor to review it.';}
        catch(e){status.textContent='Result could not be saved to this browser. Free browser storage and reload to recover it.';}
        savedResult=true;
      }displayed=true;}}
  }catch(e){status.textContent='Status unavailable. Check your connection and sign-in.';}
  finally{polling=false;}
}
button.onclick=async()=>{
  if(!input.files.length){status.textContent='Select a file (DOCX, PPTX, PDF) first.';return;}
  const lang=language.value, type=docType(), source=input.files[0];
  if(type&&source.size>1048576){alert('Document exceeds the 1048576-byte (1 MiB) limit.');return;}
  uploading=true;updateControls();notice.hidden=true;displayed=false;savedResult=false;resultName=source.name;progress.value=0;
  const url=type?null:URL.createObjectURL(source);
  const post=(path,body)=>request(path,{method:'POST',headers:{'X-OCR-Token':root.dataset.token},body});
  try{
    let payload=source;
    if(!type){
    const img=new Image();status.textContent='Preparing grayscale JPEG...';img.src=url;await img.decode();
    const canvas=document.createElement('canvas'), scale=Math.min(1,1240/Math.max(img.naturalWidth,img.naturalHeight));
    canvas.width=Math.max(1,Math.round(img.naturalWidth*scale));canvas.height=Math.max(1,Math.round(img.naturalHeight*scale));
    const ctx=canvas.getContext('2d');ctx.fillStyle='white';ctx.fillRect(0,0,canvas.width,canvas.height);ctx.drawImage(img,0,0,canvas.width,canvas.height);
    const pixels=ctx.getImageData(0,0,canvas.width,canvas.height), d=pixels.data;
    for(let i=0;i<d.length;i+=4)d[i]=d[i+1]=d[i+2]=.299*d[i]+.587*d[i+1]+.114*d[i+2];
    ctx.putImageData(pixels,0,0);
    let jpeg;
    for(const q of [.9,.8,.7,.6,.5,.4,.3,.2,.1]){
      jpeg=await new Promise(resolve=>canvas.toBlob(resolve,'image/jpeg',q));
      if(!jpeg)throw Error('JPEG conversion failed.');if(jpeg.size<200000)break;
    }
    if(jpeg.size>1048576)throw Error('JPEG exceeds 1 MiB.');
    payload=jpeg;
    }
    await post('/image-start',new URLSearchParams({size:payload.size,lang,type,transfer:transfer.value}));
    for(let p=0;p<payload.size;p+=8192){
      const end=Math.min(p+8192,payload.size), data=new FormData();data.append('image',payload.slice(p,end),String(p));
      await post('/image-slice',data);progress.value=end/payload.size;status.textContent=`Uploaded ${end} / ${payload.size} bytes`;
    }
    busy=true;uploading=false;updateControls();await poll();
  }catch(e){status.textContent=e.message;uploading=false;updateControls();}
  finally{if(url)URL.revokeObjectURL(url);}
};
setInterval(poll,900);poll();
})();</script>)HTML";
  return panel;
}
