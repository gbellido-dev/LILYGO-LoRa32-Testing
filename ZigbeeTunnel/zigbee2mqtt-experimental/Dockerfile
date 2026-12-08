FROM ghcr.io/koenkk/zigbee2mqtt:2.14.4

COPY patch-zboss.cjs /tmp/patch-zboss.cjs
RUN node /tmp/patch-zboss.cjs && rm /tmp/patch-zboss.cjs
