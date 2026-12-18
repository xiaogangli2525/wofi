"""Browser regression for the unmodified device HTML with a simulated AP."""
import io, os, zlib
from pathlib import Path
from PIL import Image
from playwright.sync_api import sync_playwright
ROOT = Path(__file__).resolve().parents[1]
MEDIA = ROOT/'HarmonyBadge/entry/src/main/resources/base/media'
PAGE = (ROOT/'clients/web/console.html').read_text()

def crc(data):
    return '%08x' % zlib.crc32(data)

def run(browser, width):
    page = browser.new_page(viewport={'width':width,'height':880})
    page.set_default_timeout(15000)
    errors = []
    page.on('pageerror',lambda e: errors.append(str(e)))
    initial = (MEDIA/'gojo_01.webp').read_bytes()
    imgs = {1:initial}
    state = dict(battery=86, charging=0, brightness=70, slot=1, seconds=595, mute=0,
                 period=0, effects=32, available=0xffffff)
    events = []
    prepared = []
    failed = []
    def serve(route):
        req = route.request
        path = req.url.split('192.168.4.1/')[-1]
        if path == '':
            return route.fulfill(body=PAGE,content_type='text/html; charset=utf-8')
        assert path.startswith('api/') and req.headers['x-wofi']=='1', path
        url, _, q = path.partition('?')
        if url == 'api/state':
            if not failed:
                failed.append('state')
                return route.abort()
            return route.fulfill(json={**state,'items':[dict(id=k,crc=crc(v),jpeg=1)
                                                       for k,v in imgs.items()]})
        if url == 'api/prepare':
            assert req.method == 'POST' and int(q) not in imgs
            prepared.append(int(q))
            if q == '3': return route.fulfill(status=409)
            return route.fulfill(body='OK prepared')
        if url == 'api/control':
            events.append(q)
            if q=='S3':return route.fulfill(status=409)
            state[dict(B='brightness',R='period',M='mute',S='slot',E='effects')[q[0]]] = int(q[1:])
            return route.fulfill(body='OK '+q)
        id,hash_ = q.split(',')
        id=int(id)
        if req.method=='GET':
            if failed == ['state']:
                failed.append('preview')
                return route.abort()
            assert hash_==crc(imgs[id])
            return route.fulfill(body=imgs[id],content_type='image/jpeg')
        if url=='api/remove':
            assert hash_==crc(imgs[id]) and state['slot']!=id
            del imgs[id]
            return route.fulfill(body='OK removed')
        b=req.post_data_buffer
        assert req.headers['content-type']=='image/jpeg' and crc(b)==hash_
        im=Image.open(io.BytesIO(b))
        assert im.size==(466,466) and im.format=='JPEG' and 'progressive' not in im.info
        assert 64<=len(b)<=65516 and id not in imgs
        imgs[id]=b
        events.append('save'+str(id))
        if id==2: return route.abort()  # stored but reply lost
        return route.fulfill(body='OK stored')
    page.route('**/*',serve)
    page.goto('http://192.168.4.1/')
    page.wait_for_function('images.size===1 && !busy')
    assert failed == ['state','preview'] and page.evaluate('connected')
    assert page.evaluate('document.documentElement.scrollWidth<=innerWidth')
    for slot in [2,3]:
        page.set_input_files('#file',MEDIA/f'gojo_{slot:02d}.webp')
        page.wait_for_function('edit && !busy')
        assert page.input_value('#target')==str(slot)
        page.locator('#zoom').press('ArrowRight')
        rect=page.locator('canvas').bounding_box()
        page.mouse.move(rect['x']+80,rect['y']+80)
        page.mouse.down();page.mouse.move(rect['x']+110,rect['y']+45);page.mouse.up()
        page.click('#send')
        page.wait_for_function('!busy && !edit')
        assert ('已保存并选中' if slot==2 else '无需重发') in page.inner_text('#message')
        assert ('未测速' if slot==2 else 'KiB/s') in page.inner_text('#message')
    assert events==['save2','S2','save3','S3'],events
    assert prepared == [2,3], prepared
    for button,value in [('fxPreset',51),('fx4',55),('fx8',63)]:
        page.click('#'+button)
        page.wait_for_function(f'!busy && state.effects==={value}')
    assert page.locator('.effects [aria-pressed=true]').count()==5
    page.select_option('#fxSpeed','2')
    page.wait_for_function('!busy && state.effects===95')
    page.wait_for_function('images.size===3')
    frame=page.evaluate('canvas.toDataURL()')
    page.wait_for_function('prior=>canvas.toDataURL()!==prior',arg=frame)
    page.click('#fxOff')
    page.wait_for_function('!busy && state.effects===64')
    assert page.locator('.effects [aria-pressed=true]').count()==0
    page.wait_for_function('!fxTimer')
    assert page.evaluate('ctx.getTransform().isIdentity')
    page.click('#refresh')
    page.wait_for_function('!busy && images.size===3')
    page.click('#mute')
    page.wait_for_function('!busy && state.mute===1')
    page.select_option('#period','10')
    page.wait_for_function('!busy && state.period===10')
    page.locator('#brightness').press('ArrowRight')
    page.wait_for_function('!busy && state.brightness===71')
    if os.environ.get('SCREENSHOTS'):
        page.evaluate('scrollTo(0,0)')
        page.screenshot(path=str(Path(os.environ['SCREENSHOTS'])/f'web{width}.png'),full_page=True)
    page.locator('.tile').nth(1).click()
    assert page.is_disabled('#remove')
    page.locator('.tile').first.click()
    page.on('dialog',lambda d:d.accept())
    page.click('#remove')
    page.wait_for_function('!busy && state.items.length===2')
    assert sorted(imgs)==[2,3]
    page.locator('.tile').first.click()
    assert page.is_disabled('#remove')
    assert page.evaluate('document.documentElement.scrollWidth<=innerWidth')
    assert not errors,errors
    print(width,events,'verified, including lost response and rejected select')
    page.close()

if __name__=='__main__':
    with sync_playwright() as p:
        browser=p.chromium.launch(executable_path=os.environ.get('CHROMIUM_PATH'))
        for width in [390,1280]:run(browser,width)
        browser.close()
