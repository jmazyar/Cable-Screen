import unittest, threading, http.client
import re
from unittest.mock import Mock
from http.server import ThreadingHTTPServer
from host import Frames, handler_for

class ProtocolTest(unittest.TestCase):
    def setUp(self):
        self.frames=Frames()
        self.frames.publish(b'example-jpeg')
        self.server=ThreadingHTTPServer(('127.0.0.1',0),handler_for(self.frames,'127.0.0.1'))
        self.thread=threading.Thread(target=self.server.serve_forever,daemon=True)
        self.thread.start()
        self.conn=http.client.HTTPConnection('127.0.0.1',self.server.server_port,timeout=5)
    def tearDown(self):
        self.conn.close()
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
    def get(self,path):
        self.conn.request('GET',path)
        response=self.conn.getresponse()
        return response.status,response.getheader('X-Frame-Sequence'),response.read()
    def test_page(self):
        status,_,body=self.get('/')
        self.assertEqual(status,200)
        self.assertIn(b'CableScreen',body)
    def test_other_viewer_is_denied(self):
        self.server.RequestHandlerClass=handler_for(self.frames,'192.0.2.1')
        self.assertEqual(self.get('/')[0],403)
        self.assertEqual(self.get('/frame')[0],403)
    def test_frame(self):
        self.assertEqual(self.get('/frame?after=0'),(200,'1',b'example-jpeg'))
        self.frames.publish(b'new')
        self.assertEqual(self.get('/frame?after=1'),(200,'2',b'new'))
    def test_invalid(self):
        self.assertEqual(self.get('/frame?after=x')[0],400)
    def test_capture_error(self):
        self.frames.fail('capture unavailable')
        self.assertEqual(self.get('/frame')[0],503)

    def test_audio_packet(self):
        audio = Frames()
        audio.audio_format = '48000,2'
        audio.publish(b'\x00\x00\x00\x00')
        self.server.RequestHandlerClass = handler_for(self.frames, '127.0.0.1', audio=audio)
        self.conn.request('GET', '/audio')
        response = self.conn.getresponse()
        self.assertEqual(response.status, 200)
        self.assertEqual(response.getheader('X-Audio-Format'), '48000,2')
        self.assertEqual(response.read(), b'\x00\x00\x00\x00')

    def test_input_requires_viewer_token_and_origin(self):
        desktop = Mock()
        self.server.RequestHandlerClass = handler_for(self.frames, '127.0.0.1', desktop_input=desktop)
        status, _, page = self.get('/')
        self.assertEqual(status, 200)
        token = re.search(rb"const inputToken='([a-f0-9]+)'", page)[1].decode()
        origin = f'http://127.0.0.1:{self.server.server_port}'
        body = '{"type":"key","key":"a"}'
        self.conn.request('POST', '/input', body, {'X-CableScreen-Input': token, 'Origin': 'http://example.test'})
        response = self.conn.getresponse()
        self.assertEqual(response.status, 403)
        response.read()
        self.conn.close()
        desktop.apply.assert_not_called()
        self.conn.request('POST', '/input', body, {'X-CableScreen-Input': token, 'Origin': origin})
        response = self.conn.getresponse()
        self.assertEqual(response.status, 204)
        response.read()
        desktop.apply.assert_called_once_with({'type': 'key', 'key': 'a'})

class ExtendedDisplayTest(unittest.TestCase):
    def setUp(self):
        self.primary = dict(left=0,top=0,width=1920,height=1080)
        self.secondary = dict(left=-2560,top=0,width=2560,height=1600)
        self.other = dict(left=1920,top=0,width=1920,height=1080)
        self.geometry = (0,0,1920,1080)
    def test_select_secondary_even_when_first(self):
        from displays import select_extended
        self.assertEqual(select_extended([{},self.secondary,self.primary],self.geometry),1)
    def test_no_extended_display(self):
        from displays import select_extended
        with self.assertRaises(ValueError):
            select_extended([{},self.primary],self.geometry)
    def test_no_primary_selection(self):
        from displays import select_extended
        with self.assertRaises(ValueError):
            select_extended([{},self.primary,self.secondary],self.geometry,1)
    def test_multiple_secondary(self):
        from displays import select_extended
        with self.assertRaises(ValueError):
            select_extended([{},self.primary,self.secondary,self.other],self.geometry)
        self.assertEqual(select_extended([{},self.primary,self.secondary,self.other],self.geometry,3),3)
if __name__=='__main__':unittest.main()
