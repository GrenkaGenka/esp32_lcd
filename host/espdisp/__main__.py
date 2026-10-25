"""Стриминг изображения с ПК на дисплей ESP32-C6.

Примеры (из папки host):
  python -m espdisp --port COM9 --source dxcam --region 0,0,800,640
  python -m espdisp --port COM9 --source test --enc raw
  python -m espdisp --port COM9 --source mss --monitor 1 --mode fill
  python -m espdisp --host espdisp.local --source dxcam      (Wi-Fi)
Замер задержки «экран -> дисплей»: python -m espdisp.latency --port COM9 | --host espdisp.local
"""

import argparse

from .capture import open_source
from .link import open_link
from .stream import Streamer


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    tgt = ap.add_mutually_exclusive_group(required=True)
    tgt.add_argument("--port", help="USB: COM-порт (Windows) или /dev/tty...")
    tgt.add_argument("--host", help="Wi-Fi: espdisp.local или IP")
    ap.add_argument("--source", default="dxcam", choices=["test", "test-heavy", "mss", "dxcam"])
    ap.add_argument("--monitor", type=int)
    ap.add_argument("--region", help="x,y,w,h в пикселях монитора")
    ap.add_argument("--mode", default="fit", choices=["fit", "fill", "stretch"])
    ap.add_argument("--enc", default="jpeg", choices=["raw", "jpeg"])
    ap.add_argument("--quality", type=int, default=95, help="стартовое и максимальное качество JPEG")
    ap.add_argument("--no-adaptive", action="store_true", help="не менять качество автоматически")
    ap.add_argument("--subsampling", type=int, default=2, choices=[0, 2], help="2 = 4:2:0, 0 = 4:4:4")
    ap.add_argument("--fps", type=float, default=30)
    ap.add_argument("--window", type=int, default=2, help="кадров без ACK «в полёте»")
    ap.add_argument("--rotate", type=int, choices=[0, 1, 2, 3])
    ap.add_argument("--duration", type=float, default=0, help="секунд, 0 = бесконечно")
    args = ap.parse_args()

    region = tuple(int(v) for v in args.region.split(",")) if args.region else None
    src = open_source(args.source, args.monitor, region)
    dev = open_link(args.port, args.host)
    st = Streamer(dev, src, args.enc, args.quality, args.subsampling, args.fps, args.window, args.mode,
                  not args.no_adaptive, args.rotate)
    try:
        st.run(args.duration)
    except KeyboardInterrupt:
        pass
    finally:
        dev.close()
        src.close()


if __name__ == "__main__":
    main()
