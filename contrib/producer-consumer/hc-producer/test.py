import fcntl
import struct
import sys

HCP_IOCTL_RUN = (
    (1 << 30)             # _IOC_WRITE
    | (ord("H") << 8)     # _IOC_TYPE
    | (0 << 0)            # _IOC_NR
    | (32 << 16)          # _IOC_SIZE
)

# struct hcp_run_config order: yield, resume, work, notify (all TSC cycles).
costs = [int(c) for c in sys.argv[1:5]] or [3000, 3000, 3000, 3000]
if len(costs) != 4:
    sys.exit("usage: test.py [yield resume work notify]")

config = struct.pack("=QQQQ", *costs)

assert struct.calcsize("=QQQQ") == 32

with open("/dev/hc-producer", "wb", buffering=0) as dev:
    fcntl.ioctl(dev.fileno(), HCP_IOCTL_RUN, config)