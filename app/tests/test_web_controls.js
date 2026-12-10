'use strict';
// Exercise real UI state and submit handlers without a browser dependency.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
function element(id = '') {
    return {id, value:'', checked:false, disabled:false, hidden:false, dataset:{}, firstChild:{textContent:''},
        handlers:{}, addEventListener(type, fn) {this.handlers[type]=fn;},
        replaceChildren() {}, append() {}, setAttribute() {}, reportValidity() {return true;},
        insertRow() {return element();}, insertCell() {return element();}};
}
const nodes = new Map();
function get(id) {if(!nodes.has(id))nodes.set(id,element(id));return nodes.get(id);}
get('scan-form').elements = ['bands','step','repeat','dwell','settle'].map(id => Object.assign(get(id),{tagName:'INPUT'}));
const state = {simulate:false,running:true,mode:'scan',phase:'observing',switching:false,stopping:false,
    frequency_locked:false,signal_present:false,tracks:[],channels:[],gain_target_db:50,gain_pending:false,
    config:{mode:'scan',bands:[[5650e6,5950e6]],step_mhz:6,gain_db:50,dwell_ms:150,settle_ms:20,repeat:1}};
let current=state;const posts=[], streams=[], retries=[];
const context = vm.createContext({document:{getElementById:get,createElement:()=>element()},
    URLSearchParams, AbortController, Date, setTimeout(fn, delay) {if(delay===1000)retries.push(fn);},
    fetch:async (url, options={}) => {
        if (url.startsWith('/api/v1/stream?')) return new Promise((_, reject) => streams.push({reject, signal:options.signal}));
        if (options.method==='POST') posts.push({url,body:options.body});
        return {ok:true,json:async()=>current};
    }});
(async()=>{
    vm.runInContext(fs.readFileSync(path.join(__dirname,'../web/app.js'),'utf8'),context);
    await new Promise(resolve=>setImmediate(resolve));
    assert.equal(get('lock-frequency').disabled,false,'frequency entry must stay editable during scanning');
    assert.equal(get('lock').disabled,false,'lock must be available during scanning');
    assert.equal(get('bands').disabled,true,'scan ranges still require stopping');
    get('lock-frequency').value='5805';
    get('lock-form').handlers.submit({preventDefault(){}});
    await new Promise(resolve=>setImmediate(resolve));
    assert.equal(posts.length,1);
    assert.equal(posts[0].url,'/api/start','direct transition must not issue a stop command');
    const form=new URLSearchParams(posts[0].body);
    assert.equal(form.get('mode'),'lock');assert.equal(form.get('frequency_mhz'),'5805');
    assert.equal(form.get('gain_db'),'50');assert.equal(form.get('step_mhz'),'6');
    current={...state,switching:true};context.testState=current;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('lock').disabled,true);assert.equal(get('lock-frequency').disabled,true);
    current={...state,mode:'lock',frequency_locked:true,lock_hz:5805e6};context.testState=current;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('lock').disabled,false,'a running lock also permits changing frequency');
    assert.equal(get('unlock').disabled,false);
    get('unlock').handlers.click();
    await new Promise(resolve=>setImmediate(resolve));
    assert.equal(new URLSearchParams(posts[1].body).get('mode'),'scan');
    context.testState={...state,tracks:[{id:1,frequency_hz:5805e6,target_hz:5805e6,
        standard:'PAL',channel:0,sync_quality:98,age_ms:0,revision:0,has_image:false}]};
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame').hidden,true);
    assert.equal(get('frame').src,undefined,'a detection alone must not fetch a BMP');
    assert.equal(get('download').hidden,true);
    assert.equal(get('lock-selected').disabled,false);
    context.testState.tracks[0]={...context.testState.tracks[0],has_image:true,revision:1,width:720,height:576};
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame').hidden,false);
    assert.equal(get('frame').src,'/image/1.bmp?revision=1');
    context.testState.mode='lock';context.testState.lock_hz=5805e6;
    const t=context.testState.tracks[0];
    Object.assign(t,{pixel_format:'UYVY422',epoch:4,active:true});
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,true,'wait for the first stream frame');
    vm.runInContext('videoReady = videoFresh = true; videoFrameMs = Date.now(); render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,false);
    t.active=false;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,false,'keep the last frame on loss of signal');
    assert.match(get('selected-detail').textContent,/Last frame/);
    t.active=true;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,false,'keep the frame until new video arrives');
    assert.match(get('selected-detail').textContent,/Last frame/);
    t.epoch++;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,false,'a new tune epoch alone need not blank the same selected signal');
    streams.at(-1).reject(new Error('Video stream ended'));
    await new Promise(resolve=>setImmediate(resolve));
    assert.match(get('selected-detail').textContent,/Last frame/);
    assert.equal(retries.length,1);
    const prior=streams.at(-1);
    retries.pop()();
    assert.ok(prior.signal.aborted);
    assert.notEqual(streams.at(-1),prior);
    assert.equal(get('frame-canvas').hidden,false,'keep the canvas while retrying transport');
    vm.runInContext('videoFresh = true; videoFrameMs = Date.now(); render(testState, true)',context);
    assert.doesNotMatch(get('selected-detail').textContent,/Last frame/);
    vm.runInContext('videoFrameMs = Date.now() - 2000; render(testState, true)',context);
    assert.match(get('selected-detail').textContent,/Last frame/,'heartbeat without video is not live');
    t.standard='NTSC';
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,true,'a different standard must not display the PAL frame');
    vm.runInContext('videoReady = videoFresh = true; videoFrameMs = Date.now()',context);
    context.testState.switching=true;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame').hidden,true,'do not load the old snapshot while switching');
    assert.equal(get('frame-canvas').hidden,true,'clear the live frame during an explicit switch');
    context.testState.switching=false;
    context.testState.lock_hz=5820e6;
    vm.runInContext('render(testState, true)',context);
    assert.equal(get('frame-canvas').hidden,true,'a different frequency must not display the old frame');
    assert.equal(get('frame').hidden,true,'do not fall back to an image from the old frequency');
    console.log('PASS live lock controls: scan to lock, lock retune, unlock, busy state, preserved settings');
})().catch(e=>{console.error(e);process.exitCode=1;});
