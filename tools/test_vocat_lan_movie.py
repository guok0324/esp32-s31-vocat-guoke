#!/usr/bin/env python3
"""Offline HTTP preview and export regression with synthetic MJPEG/AAC and muted Edge."""
from pathlib import Path
from playwright.sync_api import sync_playwright
import os, shutil, subprocess, tempfile
sandbox=tempfile.TemporaryDirectory()
v=Path(sandbox.name)
ff=os.environ.get('FFMPEG') or shutil.which('ffmpeg')
if not ff:raise SystemExit('Set FFMPEG to a local FFmpeg binary')
w=Path(__file__).resolve().parents[1]/Path('brookesia-s31/examples/agent/chatbot/main/modules/web/web_console_html.hpp')
s=w.read_text(encoding='utf8')
code='const q=id=>document.getElementById(id);\n'+s[s.index('let lanPreview'):s.index('async function mkFolder')]
def run(*args):
 return subprocess.run([str(ff),'-nostdin','-v','error','-y',*args],check=True,capture_output=True).stdout
for codec,out in [('mjpeg','clip'),('libx264','normal'),('mjpeg','silent')]:
 if not (v/(out+'.mp4')).exists():
  run('-f','lavfi','-i','testsrc2=size=640x352:rate=20:duration=2.4',*(['-f','lavfi','-i','sine=frequency=440:sample_rate=16000:duration=2.4','-c:a','aac'] if out!='silent' else []),'-c:v',codec,'-pix_fmt','yuvj420p' if codec=='mjpeg' else 'yuv420p',str(v/(out+'.mp4')))
def fixture(route):
 if '/api/' in route.request.url:
  name=route.request.url.split('=')[-1]
  return route.fulfill(content_type='video/mp4',body=(v/(name+'.mp4')).read_bytes() if name in ['clip','silent','normal'] else b'bad')
 return route.fulfill(content_type='text/html; charset=utf-8',body='<meta name="viewport" content="width=device-width"><style>'+s[s.index('<style>')+7:s.index('</style>')]+'</style>'+s[s.index('<div class="modal"'):s.index('</div>',s.index('id="modalBody"'))+6]+'</div></div>')
with sync_playwright() as p:
 b=p.chromium.launch(channel="msedge",headless=True,args=['--mute-audio'])
 for mobile in [False,True]:
  page=b.new_page(viewport={'width':390 if mobile else 1220,'height':740},is_mobile=mobile,has_touch=mobile,accept_downloads=True)
  page.set_default_timeout(8000)
  errors=[];page.on('pageerror',lambda e:errors.append(str(e)))
  page.route('**/*',fixture);page.goto('http://fixture.test/')
  assert page.evaluate('!isSecureContext && typeof VideoEncoder==="undefined"')
  page.add_script_tag(content=code)
  def load(k):page.evaluate("k=>previewFile(k,k+'.mp4','vid')",k)
  load('clip')
  try:
   page.wait_for_function("document.querySelector('canvas')?.width===640 && !document.querySelector('.film-controls button').disabled")
   page.wait_for_function("document.querySelector('audio')?.readyState>=2")
   page.locator('.film-controls button').click()
   page.wait_for_function("document.querySelector('audio').currentTime>.3")
   page.locator('.film-controls button').click()
   initial=page.evaluate("document.querySelector('canvas').toDataURL().slice(-12000)")
   page.evaluate("()=>{const a=document.querySelector('.film-controls input');a.value=1.7;a.dispatchEvent(new Event('input'))}")
   page.wait_for_timeout(120)
   assert initial!=page.evaluate("document.querySelector('canvas').toDataURL().slice(-12000)")
   assert page.evaluate('document.documentElement.scrollWidth<=innerWidth')
   page.screenshot(path=str(v/('mobile.png' if mobile else 'desktop.png')))
   out=v/('mob.mp4' if mobile else 'edge.mp4')
   page.locator('.film-actions button').click()
   page.locator('.mc-original').wait_for()
   assert page.locator('.mc-convert').is_enabled()
   assert page.evaluate('document.documentElement.scrollWidth<=innerWidth')
   page.keyboard.press('Escape')
   page.locator('.movie-choice').wait_for(state='hidden')
   if mobile:
    page.evaluate("closeModal();downloadLocalVideo('clip','clip.mp4')")
   else:page.locator('.film-actions button').click()
   page.locator('.mc-convert').click()
   page.wait_for_function("document.querySelector('.film-actions a.primary')?.href.startsWith('blob:')")
   import base64
   result=page.evaluate("""async()=>{const r=await fetch(document.querySelector('.film-actions a.primary').href);const reader=new FileReader();reader.readAsDataURL(await r.blob());return new Promise(resolve=>reader.onload=()=>resolve(reader.result.split(',')[1]))}""")
   out.write_bytes(base64.b64decode(result))
   info=subprocess.run([str(ff),'-hide_banner','-i',str(out),'-f','null','-'],capture_output=True)
   log=info.stderr.decode('utf8','ignore')
   print([l.strip()[:96] for l in log.splitlines() if 'Video: h264' in l or 'Audio: aac' in l or 'Duration:' in l][:3])
   assert 'Video: h264' in log and 'Audio: aac' in log and info.returncode==0
   sound=run('-i',str(out),'-vn','-f','s16le','-')
   import array
   assert len(sound)>60000 and max(array.array("h",sound))>500
   page.evaluate("window.original=null;HTMLAnchorElement.prototype.click=function(){window.original=[this.download,this.href]}")
   page.locator('.film-actions button').click()
   page.locator('.mc-original').click()
   assert page.evaluate("original[0]==='clip.mp4' && original[1].startsWith('blob:')")
   page.evaluate("closeModal();downloadLocalVideo('/sdcard/录像/abc.mp4','abc.mp4')")
   page.locator('.mc-original').click()
   assert page.evaluate("original[0]==='abc.mp4' && original[1].endsWith('abc.mp4&download=1')")
   load('normal');page.wait_for_function("document.querySelector('video')?.videoWidth===640")
   load('bad');page.wait_for_function("document.querySelector('[role=status]').textContent.includes('索引')")
   load('silent');page.wait_for_function("document.querySelector('canvas')?.width===640")
   page.locator('.film-controls button').click()
   page.wait_for_function("document.querySelector('.film-controls input').value>.2")
   page.locator('.film-actions button').click()
   page.locator('.mc-convert').click()
   page.wait_for_timeout(100)
   assert page.locator('.film-actions button').inner_text()=='取消导出'
   page.locator('.film-actions button').click()
   page.wait_for_function("document.querySelector('.film-actions button').innerText==='下载'")
   page.locator('.film-actions button').click()
   page.locator('.mc-cancel').click()
   assert not page.locator('.movie-choice[open]').count()
   page.evaluate("closeModal()");page.wait_for_timeout(200)
   assert page.evaluate("!lanPreview && !document.querySelector('canvas,audio,video')")
   print('PASS HTTP mobile layout' if mobile else 'PASS HTTP desktop','MJPEG/AAC, seek, silent, H264, cancel; errors',errors)
   assert not errors
  except:
   print('STATE',page.locator('#modalBody').inner_text(),errors)
   raise
  finally:page.close()
 b.close()
