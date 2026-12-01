"""来源配置联调：只使用生成的彩条，不开启用户摄像头。"""
import concurrent.futures
import http.client
import http.server
import json
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path
from argparse import Namespace
from test_segments import validate
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from serve_windows_camera import CameraServer, CameraHandler

class SilentCamera(CameraHandler):
    def log_message(self, *args): pass

with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
    folder=Path(temporary)
    args=Namespace(ffmpeg="/usr/bin/ffmpeg",test_source=True,device=None,size=None,fps=None)
    source=CameraServer(("127.0.0.1",0),args)
    source.RequestHandlerClass=SilentCamera
    threading.Thread(target=source.serve_forever,daemon=True).start()
    url=f"http://127.0.0.1:{source.server_port}/camera.ts"
    proc=None
    def launch(extra=()):
        global proc, port
        proc=subprocess.Popen([str(ROOT/"build/video_serve"),str(folder),"0",*extra],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        assert select.select([proc.stdout],[],[],5)[0]
        line=proc.stdout.readline()
        assert line, proc.stderr.read()
        port=int(line.split(":")[-1].split("/")[0])
    def stop():
        proc.send_signal(signal.SIGINT);proc.wait(timeout=15)
        assert proc.returncode==0,proc.stderr.read()
    def request(path,method="GET",data=None,custom=True):
        c=http.client.HTTPConnection("127.0.0.1",port,timeout=15)
        headers={"Content-Type":"application/x-www-form-urlencoded"}
        if custom:headers["X-Recorder-Control"]="1"
        c.request(method,path,urllib.parse.urlencode(data) if data is not None else None,headers)
        r=c.getresponse();b=r.read();code=r.status;c.close()
        return code,json.loads(b)
    def wait(state):
        deadline=time.monotonic()+12
        while time.monotonic()<deadline:
            status=request("/api/recorder/status")[1]
            if status["state"]==state:return status
            time.sleep(.05)
        raise AssertionError(status)
    try:
        launch()
        assert request("/api/source")[1]=={"url":""}
        assert not request("/api/recorder/status")[1]["enabled"]
        for invalid in ["file:///etc/passwd","","ftp://example.com/a","http://","http://a\nxx","http://user@/a"]:
            assert request("/api/source","POST",{"url":invalid})[0]==400
        assert request("/api/source","POST",{"url":url},custom=False)[0]==403
        assert request("/api/source/test","POST",{"url":url},custom=False)[0]==403
        code,info=request("/api/source/test","POST",{"url":url})
        assert code==200 and info=={"codec":"h264","width":320,"height":240},(code,info)
        assert request("/api/source")[1]["url"]=="" # 测试不保存、不录像
        deadline=time.monotonic()+4
        while source.capture is not None and time.monotonic()<deadline:time.sleep(.05)
        assert request("/api/source","POST",{"url":url})[0]==200
        assert (folder/".camera-source").stat().st_mode & 0o777 == 0o600
        assert request("/api/recorder/status")[1]["enabled"]
        assert request("/api/recorder/start","POST",{"total_seconds":20,"segment_seconds":1,"retries":0})[0]==202
        active=wait("recording")
        assert request("/api/source","POST",{"url":url+"?new"})[0]==409
        assert request("/api/source/test","POST",{"url":url})[0]==409
        assert request("/api/source")[1]["url"]==url
        time.sleep(2)
        request("/api/recorder/stop","POST")
        wait("stopped");validate(Path(active["directory"]))
        print("PASS source validation, successful real probe, request protection, unchanged source after test, recording and switch lock")
        stop();launch()
        assert request("/api/source")[1]["url"]==url
        stop();launch(("--source",url+"?override"))
        assert request("/api/source")[1]["url"]==url+"?override"
        stop();launch()
        assert request("/api/source")[1]["url"]==url
        # 无视频输入失败，不能改变保存来源。
        assert request("/api/source/test","POST",{"url":"http://127.0.0.1:1/no-camera"})[0]==400
        assert request("/api/source")[1]["url"]==url
        print("PASS restart persistence, command-line override, failed probe preserves source")
        class Hanging(http.server.BaseHTTPRequestHandler):
            def do_GET(self): time.sleep(12)
            def log_message(self,*args):pass
        hanging=http.server.ThreadingHTTPServer(("127.0.0.1",0),Hanging)
        threading.Thread(target=hanging.serve_forever,daemon=True).start()
        try:
            with concurrent.futures.ThreadPoolExecutor() as pool:
                began=time.monotonic()
                future=pool.submit(request,"/api/source/test","POST",{"url":f"http://127.0.0.1:{hanging.server_port}/hang"})
                time.sleep(.3)
                assert request("/api/recorder/status")[0]==200
                assert request("/api/source","POST",{"url":url})[0]==409
                assert request("/api/source/test","POST",{"url":url})[0]==409
                assert request("/api/recorder/start","POST",{})[0]==409
                assert future.result()[0]==400
                assert time.monotonic()-began<11
        finally:hanging.shutdown();hanging.server_close()
        assert request("/api/source","POST",{"url":url})[0]==200
        print("PASS stalled input times out, status responsive, parallel test/start/save locked and recovered")
    finally:
        if proc is not None and proc.poll() is None:stop()
        source.shutdown();source.stop_capture();source.server_close()
print("All source configuration checks passed.")
