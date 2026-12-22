#!/usr/bin/env python3
"""PC stand-in for the car screen: shows the AA H.264 stream from stdin, sends mouse as touches.

usage (as aahu's video command):  aahu -u -P FIFO -V "python3 viewer.py FIFO"
Mouse button 1 down / drag / up -> lines "0|2|1 x y" (AA video pixels) written to FIFO, which
aahu reads and forwards as AA touch events. Needs python3-av, python3-tk, python3-pil.imagetk.
"""
import os, sys, threading, queue, time
import av
import tkinter as tk
from PIL import ImageTk

W, H = 1280, 720
fifo_path = sys.argv[1] if len(sys.argv) > 1 else None
frames = queue.Queue(maxsize=2)
SNAP = os.environ.get('AA_SNAP')        # save the picture here every 5 s (e.g. /tmp/aa-last.png)
last_snap = [0.0]

def decode():
    codec = av.CodecContext.create('h264', 'r')
    src = sys.stdin.buffer
    n = 0
    while True:
        data = src.read1(65536) if hasattr(src, 'read1') else src.read(4096)
        if not data:
            break
        try:
            packets = codec.parse(data)
        except Exception as e:
            print('viewer: parse error', e, file=sys.stderr); continue
        for pkt in packets:
            try:
                for fr in codec.decode(pkt):
                    n += 1
                    if n == 1: print('viewer: first frame %dx%d' % (fr.width, fr.height), file=sys.stderr, flush=True)
                    img = fr.to_image()
                    if SNAP and time.time() - last_snap[0] > 5:      # for remote checking
                        last_snap[0] = time.time()
                        try: img.save(SNAP)
                        except OSError: pass
                    try: frames.put_nowait(img)
                    except queue.Full:
                        try: frames.get_nowait()
                        except queue.Empty: pass
                        frames.put_nowait(img)
            except Exception as e:
                print('viewer: decode error', e, file=sys.stderr)
    frames.put(None)

root = tk.Tk()
root.title('DH Android Auto (PC test)')
canvas = tk.Canvas(root, width=W, height=H, bg='black', highlightthickness=0)
canvas.pack()
canvas.create_text(W // 2, H // 2, text='waiting for the phone...', fill='gray', font=('Sans', 24))
photo = None
fifo = None

def touch(action, ev):
    global fifo
    if not fifo_path: return
    try:
        if fifo is None:
            fifo = open(fifo_path, 'w', buffering=1)
        fifo.write('%d %d %d\n' % (action, max(0, min(W - 1, ev.x)), max(0, min(H - 1, ev.y))))
    except OSError as e:
        print('viewer: touch fifo', e, file=sys.stderr); fifo = None

canvas.bind('<ButtonPress-1>', lambda e: touch(0, e))
canvas.bind('<B1-Motion>', lambda e: touch(2, e))
canvas.bind('<ButtonRelease-1>', lambda e: touch(1, e))

def pump():
    global photo
    try:
        img = frames.get_nowait()
    except queue.Empty:
        root.after(10, pump); return
    if img is None:
        root.destroy(); return
    if img.size != (W, H): img = img.resize((W, H))
    photo = ImageTk.PhotoImage(img)
    canvas.delete('all'); canvas.create_image(0, 0, anchor='nw', image=photo)
    root.after(5, pump)

threading.Thread(target=decode, daemon=True).start()
root.after(10, pump)
root.mainloop()
