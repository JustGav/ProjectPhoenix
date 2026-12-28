# The "Unavailable" picture, as an image and as a stream, and the browser player.
FROM python:3.13-alpine AS media
RUN apk add --no-cache ffmpeg font-dejavu
WORKDIR /media
RUN ffmpeg -loglevel error -f lavfi -i "color=c=0x1a2124:s=1280x720" -frames:v 1 \
      -vf "drawtext=fontfile=/usr/share/fonts/dejavu/DejaVuSans.ttf:text=Unavailable:fontcolor=0xe6ecee:fontsize=84:x=(w-tw)/2:y=(h-th)/2" \
      unavailable.png \
    && ffmpeg -loglevel error -loop 1 -framerate 25 -i unavailable.png \
      -f lavfi -i anullsrc=r=48000:cl=stereo -t 10 -c:v libx264 -tune stillimage \
      -pix_fmt yuv420p -g 25 -c:a aac -b:a 64k -f mpegts unavailable.ts
RUN wget -q -O hls.tgz https://registry.npmjs.org/hls.js/-/hls.js-1.7.5.tgz \
    && echo "abcddc768851c45d70afb3edade9b3e5a2307e2d8380232446b0d51073e1a14e  hls.tgz" | sha256sum -c - \
    && tar xzf hls.tgz package/dist/hls.light.min.js package/LICENSE \
    && mv package/dist/hls.light.min.js hls.js && mv package/LICENSE hls.LICENSE \
    && rm -r hls.tgz package

FROM python:3.13-alpine

RUN apk add --no-cache ffmpeg iproute2 wireguard-tools-wg \
    && pip install --no-cache-dir --root-user-action=ignore \
        aiohttp==3.14.5 aiodns==4.0.4 pycares==5.2.1

COPY --from=media /media /media
COPY app /app
WORKDIR /app
ENV PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1
CMD ["python", "main.py"]
