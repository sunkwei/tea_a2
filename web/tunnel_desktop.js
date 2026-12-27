/* TEA DESKTOP -- 看对面的屏幕，顺手把鼠标键盘送过去。
 *
 * 画面每 0.5 秒取一次（对面每 0.5 秒发一张），画在一张 canvas 上。
 * 鼠标和键盘攒成小批次，一起 POST 过去，免得一个动作一个请求。
 *
 * 页面自己会算坐标：浏览器的位置换算成「画面里的像素」，对面再换算成
 * 它自己屏幕上的位置（那边知道自己的屏幕有多大）。
 */
(function () {
  'use strict';

  var canvas = document.getElementById('screen');
  var ctx = canvas.getContext('2d');
  var dot = document.getElementById('dot');
  var meta = document.getElementById('meta');
  var textline = document.getElementById('textline');
  var imebtn = document.getElementById('imebtn');
  var info = { frame_width: 0, frame_height: 0, screen_width: 0, screen_height: 0 };

  /* The input method of the machine on the other side. */
  var imeKind = '';
  var imeActive = false;
  var imeKnown = false;

  var pending = [];          // 攒着要发的事件
  var sending = false;
  var lastFrameAt = 0;

  function setDot(kind) {
    dot.className = 'dot' + (kind ? ' ' + kind : '');
  }

  function say(text) {
    meta.textContent = text;
  }

  /* ---- 画面 ---- */
  /* ---- H.264: the browser decodes it by itself (WebCodecs) ---- */
  var decoder = null;
  var decoderCodec = '';
  var avcInfoCache = null;     // the SPS/PPS of the last key frame
  var frameNo = 0;
  var lastSeq = 0;             // the last picture number we have
  /* The part of each picture that changed (the other side works it out:
     it still has the picture before this one, so it can compare them).
     The number of the picture is the key. */
  var rects = {};
  /* We asked for a key frame and are waiting for it. A viewer that just
     joined cannot decode a delta frame (it has no picture to start
     from), so it asks for one. */
  var keyRequested = false;
  var keyRequestedAt = 0;

  function canDecodeH264() {
    return typeof window.VideoDecoder !== 'undefined' &&
           typeof window.EncodedVideoChunk !== 'undefined';
  }

  /* Annex-B (the bytes carry the start codes) -> the NAL units. */
  function annexBUnits(bytes) {
    var units = [];
    var start = -1;
    var i = 0;
    while (i + 2 < bytes.length) {
      if (bytes[i] === 0 && bytes[i + 1] === 0 && bytes[i + 2] === 1) {
        if (start >= 0) units.push(bytes.subarray(start, i));
        start = i + 3;
        i += 3;
      } else {
        i++;
      }
    }
    if (start >= 0) units.push(bytes.subarray(start, bytes.length));
    return units;
  }

  function hex2(n) {
    var s = n.toString(16);
    return s.length < 2 ? '0' + s : s;
  }

  /* The decoder's description (the avcC) and the codec string, from the
     SPS and the PPS that come with the picture. */
  function avcInfo(units) {
    var sps = null;
    var pps = null;
    for (var i = 0; i < units.length; i++) {
      if (!units[i].length) continue;
      var type = units[i][0] & 0x1f;
      if (type === 7) sps = units[i];
      else if (type === 8) pps = units[i];
    }
    if (!sps || !pps || sps.length < 4) return null;
    var description = new Uint8Array(11 + sps.length + pps.length);
    var at = 0;
    description[at++] = 1;          // the version
    description[at++] = sps[1];     // the profile
    description[at++] = sps[2];     // the compatibility
    description[at++] = sps[3];     // the level
    description[at++] = 0xff;      // one SPS, the lengths are four bytes
    description[at++] = 0xe1;
    description[at++] = (sps.length >> 8) & 0xff;
    description[at++] = sps.length & 0xff;
    description.set(sps, at);
    at += sps.length;
    description[at++] = 1;          // one PPS
    description[at++] = (pps.length >> 8) & 0xff;
    description[at++] = pps.length & 0xff;
    description.set(pps, at);
    return {
      codec: 'avc1.' + hex2(sps[1]) + hex2(sps[2]) + hex2(sps[3]),
      description: description
    };
  }

  /* The NAL units with the length in front (what the decoder wants). */
  function toLengthPrefixed(units) {
    var total = 0;
    var i;
    for (i = 0; i < units.length; i++) total += 4 + units[i].length;
    var out = new Uint8Array(total);
    var at = 0;
    for (i = 0; i < units.length; i++) {
      var len = units[i].length;
      out[at++] = (len >>> 24) & 0xff;
      out[at++] = (len >>> 16) & 0xff;
      out[at++] = (len >>> 8) & 0xff;
      out[at++] = len & 0xff;
      out.set(units[i], at);
      at += len;
    }
    return out;
  }

  /* The pictures of the stream come in one body:
       4 bytes  how many
       per picture: 4 bytes the number, 1 byte (1 = a key frame),
                    4 bytes the length, then the bytes
     and after them the parts that changed:
       4 bytes  how many
       per part: 4 bytes the number of the picture, then 4 bytes each:
                  x, y, width, height
     A part with a width of 0 means "nothing changed": the picture that
     is on the canvas is still right. A part that is not there at all
     means the other side did not say: the whole picture has to be
     painted. */
  function unpackPictures(buffer) {
    var view = new DataView(buffer);
    // The numbers are written big endian (the way the tunnel writes all
    // of its numbers), so they are read that way here too.
    var count = view.getUint32(0, false);
    var at = 4;
    var out = [];
    for (var i = 0; i < count; i++) {
      if (at + 9 > buffer.byteLength) break;
      var seq = view.getUint32(at, false); at += 4;
      var key = view.getUint8(at) !== 0; at += 1;
      var length = view.getUint32(at, false); at += 4;
      if (at + length > buffer.byteLength) break;
      out.push({ seq: seq, key: key, bytes: new Uint8Array(buffer, at, length) });
      at += length;
    }
    // The parts that changed, after the pictures. A viewer that does not
    // know this part stops reading after the pictures and paints the
    // whole picture every time, as it always did.
    var parts = {};
    if (at + 4 <= buffer.byteLength) {
      var partCount = view.getUint32(at, false); at += 4;
      for (var j = 0; j < partCount; j++) {
        if (at + 20 > buffer.byteLength) break;
        var pseq = view.getUint32(at, false); at += 4;
        var x = view.getUint32(at, false); at += 4;
        var y = view.getUint32(at, false); at += 4;
        var w = view.getUint32(at, false); at += 4;
        var h = view.getUint32(at, false); at += 4;
        parts[pseq] = { x: x, y: y, w: w, h: h };
      }
    }
    return { pictures: out, parts: parts };
  }

  function feedH264(picture) {
    if (!canDecodeH264()) {
      say('这个浏览器不会解 H.264（要用 WebCodecs：Chrome / Edge / Firefox 都行）');
      setDot('bad');
      return;
    }
    var units = annexBUnits(picture.bytes);
    var info = avcInfo(units);
    if (info) {
      avcInfoCache = info;
    } else {
      info = avcInfoCache;   // a delta frame has no SPS of its own
    }
    if (!info) {
      // There is nothing to decode with yet: the picture needs a key
      // frame (the one that carries the SPS and the PPS). Ask for it.
      askKeyframe();
      return;
    }
    if (picture.key) {
      // A key frame stands on its own: the decoder can start over here.
      if (decoder) {
        try { decoder.close(); } catch (e) { /* it is already gone */ }
        decoder = null;
      }
      frameNo = 0;
    }
    if (!ensureDecoder(info)) return;
    // Too far behind: skip this one rather than pile up.
    if (decoder.decodeQueueSize > 8) return;
    // The number of the picture travels in the timestamp: that is how
    // the picture that comes back from the decoder is matched with the
    // part that changed in it.
    frameNo++;
    decoder.decode(new EncodedVideoChunk({
      type: picture.key ? 'key' : 'delta',
      timestamp: picture.seq * 1000,
      data: toLengthPrefixed(units)
    }));
  }

  function ensureDecoder(info) {
    if (decoder && decoderCodec === info.codec) return true;
    if (decoder) {
      try { decoder.close(); } catch (e) { /* it is already gone */ }
      decoder = null;
    }
    decoder = new VideoDecoder({
      output: function (frame) {
        if (canvas.width !== frame.displayWidth || canvas.height !== frame.displayHeight) {
          canvas.width = frame.displayWidth;
          canvas.height = frame.displayHeight;
        }
        /* Only the part that changed is painted: the rest of the picture
           is already on the canvas. The part is in the picture's own
           pixels, and the canvas is the picture's size, so they are the
           same. */
        var seq = Math.round(frame.timestamp / 1000);
        var part = partOf(seq);
        if (!part || paintedSeq !== seq - 1) {
          // Nothing was said about this picture, or the picture before it
          // is not on the canvas (the viewer just joined, or it missed
          // one): paint all of it.
          ctx.drawImage(frame, 0, 0);
        } else if (part.w > 0 && part.h > 0) {
          // Only the part that changed: the rest of the picture is
          // already on the canvas.
          var x = Math.max(0, Math.min(part.x, frame.displayWidth));
          var y = Math.max(0, Math.min(part.y, frame.displayHeight));
          var w = Math.max(0, Math.min(part.w, frame.displayWidth - x));
          var h = Math.max(0, Math.min(part.h, frame.displayHeight - y));
          if (w > 0 && h > 0) ctx.drawImage(frame, x, y, w, h, x, y, w, h);
        }
        // A part with a width of 0 means "nothing changed": the canvas
        // is already right, so nothing is painted.
        paintedSeq = seq;
        drawnFrames++;
        frame.close();
        lastFrameAt = Date.now();
        setDot('ok');
      },
      error: function (e) {
        decodeError = (e && e.message) ? e.message : String(e);
        setDot('bad');
        decoder = null;
        // The decoder is lost: it needs a key frame to start over, and
        // the canvas cannot be trusted any more (the picture on it is
        // not the one the decoder would produce).
        paintedSeq = -1;
        askKeyframe();
      }
    });
    decoder.configure({
      codec: info.codec,
      description: info.description,
      optimizeForLatency: true
    });
    decoderCodec = info.codec;
    frameNo = 0;
    return true;
  }

  /* The part that changed, by the number of the picture. The number
     travels in the timestamp of the chunk, so the picture that comes back
     from the decoder is matched with the part that belongs to it (the
     decoder may drop a picture when it is too far behind, and then a
     list in order would not line up any more). */
  function partOf(seq) {
    return rects[seq] || null;
  }

  /* The number of the picture that is on the canvas. The part that
     changed says what changed *since that picture*, so it can only be
     used when that picture is the one before this one: a viewer that
     just joined (or one that missed a picture) has to paint all of it. */
  var paintedSeq = -1;

  /* Ask the other side for a key frame: a viewer that just joined (or
     one whose decoder got lost) cannot decode a delta frame. */
  function askKeyframe() {
    var now = Date.now();
    // Not more than once every two seconds: the answer takes a moment
    // to come, and asking again and again would not make it faster.
    if (keyRequested && now - keyRequestedAt < 2000) return;
    keyRequested = true;
    keyRequestedAt = now;
    fetch('api/control/keyframe', { method: 'POST', cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (d) {
        if (d && d.ok === false) {
          // The other side is not there (yet): try again later.
          keyRequested = false;
        }
      })
      .catch(function () { keyRequested = false; });
  }

  function poll() {
    fetch('api/control/info', { cache: 'no-store' }).then(function (r) {
      return r.json();
    }).then(function (d) {
      info = d || info;
      var size = (info.frame_width || 0) + 'x' + (info.frame_height || 0);
      var screen = (info.screen_width || 0) + 'x' + (info.screen_height || 0);
      // The bitrate is what the tunnel is really using: the control side
      // measures the bytes that came over the screen channel in the last
      // ten seconds. A screen that stands still sends nothing, so this
      // falls to zero - which is the point.
      var rate = (info.kb_per_s === undefined || info.kb_per_s === null)
          ? null : Math.round(info.kb_per_s);
      say('画面 ' + size + ' · 屏幕 ' + screen + ' · 已收 ' + (info.frames || 0) + ' 帧' +
          (info.codec ? ' · ' + info.codec.toUpperCase() : '') +
          (rate !== null ? ' · 平均码率 ' + rate + 'KB/s' : '') +
          (imeKnown ? ' · 输入法 ' + imeKind + (imeActive ? '（开着）' : '（关着）') : ''));
      // The input method of the other machine: the button switches it,
      // and the operator has to see that it is on (it would translate
      // what they type).
      imeKind = info.ime_kind || '';
      imeActive = !!info.ime_active;
      imeKnown = !!imeKind;
      if (imebtn) {
        imebtn.disabled = !imeKnown;
        imebtn.textContent = imeKnown
            ? ('输入法 ' + imeKind + (imeActive ? ' 开' : ' 关'))
            : '输入法';
        imebtn.className = imeActive ? 'on' : '';
        imebtn.title = imeKnown
            ? (imeActive ? '点一下关掉对面的输入法' : '点一下打开对面的输入法')
            : '对面没有输入法';
      }
      if (info.error) {
        setDot('bad');
        say(info.error);
      } else if (inputError && Date.now() - inputErrorAt < 6000) {
        setDot('bad');
        say('输入没有送到：' + inputError);
      } else if (info.locked) {
        // 对面锁屏了：画面不会再变。与其让人盯着一个不动的画面猜，
        // 不如直接说清楚。
        setDot('wait');
        say(info.note || '对面的电脑锁屏了，等它解锁');
      }
    }).catch(function () { setDot('bad'); });

    fetch('api/control/frames?since=' + lastSeq, { cache: 'no-store' })
      .then(function (r) {
        if (r.status !== 200) return null;
        var codec = r.headers.get('X-Codec') || 'jpeg';
        return r.arrayBuffer().then(function (buf) {
          var unpacked = unpackPictures(buf);
          return { codec: codec, pictures: unpacked.pictures, parts: unpacked.parts };
        });
      }).then(function (batch) {
        if (!batch) {
          setDot('wait');
          return;
        }
        batch.pictures.forEach(function (picture) {
          lastSeq = picture.seq;
          // The part that changed goes with the picture (by its number).
          if (batch.parts[picture.seq]) rects[picture.seq] = batch.parts[picture.seq];
          feedH264(picture);
        });
        // The parts of the old pictures are of no use any more: the
        // decoder is never that far behind.
        var oldest = lastSeq - 64;
        Object.keys(rects).forEach(function (seq) {
          if (Number(seq) < oldest) delete rects[seq];
        });
        // A key frame came: the wait is over.
        if (batch.pictures.some(function (p) { return p.key; })) keyRequested = false;
      }).catch(function () { setDot('bad'); });
  }

  /* ---- 坐标：浏览器的位置 -> 画面里的像素 ---- */
  function picturePoint(ev) {
    var rect = canvas.getBoundingClientRect();
    if (!rect.width || !rect.height) return null;
    var x = (ev.clientX - rect.left) * (canvas.width / rect.width);
    var y = (ev.clientY - rect.top) * (canvas.height / rect.height);
    return { x: Math.round(x), y: Math.round(y) };
  }

  function push(event) {
    pending.push(event);
    if (pending.length > 64) pending.shift();
  }

  // The reason the last input did not go through, and when it was said
  // (the message is shown for a few seconds, then it goes away).
  var inputError = '';
  var inputErrorAt = 0;

  function flush() {
    if (sending || !pending.length) return;
    sending = true;
    var events = pending.splice(0, pending.length);
    fetch('api/control/input', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ events: events })
    }).then(function (r) { return r.json(); }).then(function (d) {
      if (d && d.ok === false) {
        setDot('bad');
        // The other side says why (for example the window in front runs as
        // administrator and a normal desktop side may not drive it): show
        // it, instead of leaving only a red dot.
        if (d.error) {
          inputError = String(d.error);
          inputErrorAt = Date.now();
        }
      } else {
        inputError = '';
      }
    }).catch(function () {
      setDot('bad');
      // 送不出去的事件丢掉，不要攒成一个越来越长的队列。
    }).then(function () {
      sending = false;
    });
  }

  /* ---- 鼠标 ---- */
  canvas.addEventListener('mousemove', function (ev) {
    var p = picturePoint(ev);
    if (!p) return;
    push({ t: 'move', x: p.x, y: p.y });
  });
  canvas.addEventListener('mousedown', function (ev) {
    ev.preventDefault();
    canvas.focus();
    var p = picturePoint(ev);
    if (!p) return;
    push({ t: 'down', x: p.x, y: p.y, b: ev.button | 0 });
    flush();
  });
  canvas.addEventListener('mouseup', function (ev) {
    var p = picturePoint(ev);
    if (!p) return;
    push({ t: 'up', x: p.x, y: p.y, b: ev.button | 0 });
    flush();
  });
  canvas.addEventListener('contextmenu', function (ev) { ev.preventDefault(); });
  canvas.addEventListener('wheel', function (ev) {
    ev.preventDefault();
    push({ t: 'wheel', d: ev.deltaY < 0 ? 120 : -120 });
    flush();
  }, { passive: false });

  /* ---- 键盘 ---- */
  // 特殊键给虚拟键码，普通键给字符（对面按字符打出来）。
  var KEYS = {
    Enter: 13, Tab: 9, Escape: 27, Backspace: 8, Delete: 46,
    ArrowUp: 38, ArrowDown: 40, ArrowLeft: 37, ArrowRight: 39,
    Home: 36, End: 35, PageUp: 33, PageDown: 34, Shift: 16, Control: 17, Alt: 18
  };
  canvas.addEventListener('keydown', function (ev) {
    ev.preventDefault();
    push({ t: 'key', down: true, vk: KEYS[ev.key] || 0, text: ev.key.length === 1 ? ev.key : '' });
    flush();
  });
  canvas.addEventListener('keyup', function (ev) {
    ev.preventDefault();
    push({ t: 'key', down: false, vk: KEYS[ev.key] || 0, text: ev.key.length === 1 ? ev.key : '' });
    flush();
  });

  /* ---- 中文：一整串字 ---- */
  /* 键盘事件只能带一个键，中文打不进去（对面没有那个键）。所以有一个
     输入框：在自己的输入法里打好字，回车，整串送到对面去（对面那边
     是走剪贴板粘进去的，键盘上有的字符还是直接敲）。 */
  if (textline) {
    textline.addEventListener('keydown', function (ev) {
      if (ev.key !== 'Enter') return;
      ev.preventDefault();
      var text = textline.value;
      textline.value = '';
      if (!text) return;
      push({ t: 'text', text: text });
      flush();
    });
  }

  /* ---- 对面的输入法：开/关 ---- */
  if (imebtn) {
    imebtn.addEventListener('click', function () {
      if (!imeKnown) return;
      push({ t: 'ime', active: !imeActive });
      flush();
    });
  }

  /* ---- 给外面看一眼的状态 ---- */
  /* 调试和自动化测试用：浏览器里跑 window.teaTunnelDesk.state() 就能看到
     现在解了多少帧、画面多大、最后一张是什么样子。 */
  var drawnFrames = 0;
  var decodeError = '';
  window.teaTunnelDesk = {
    state: function () {
      return {
        frames: frameNo,
        drawn: drawnFrames,
        kbPerS: info.kb_per_s === undefined ? null : info.kb_per_s,
        error: decodeError,
        lastSeq: lastSeq,
        width: canvas.width,
        height: canvas.height,
        codec: decoderCodec,
        canDecode: canDecodeH264(),
        meta: meta.textContent,
        dot: dot ? dot.className : '',
        imeKind: imeKind,
        imeActive: imeActive,
        imeKnown: imeKnown
      };
    },
    /* 最后画上去的那一帧：整张画布上每隔一段取一个像素（看得出画没画
       上东西）。 */
    sample: function () {
      try {
        var ctx = canvas.getContext('2d');
        var w = canvas.width, h = canvas.height;
        var d = ctx.getImageData(0, 0, w, h).data;
        var out = [];
        var step = Math.max(1, Math.floor(Math.min(w, h) / 16));
        for (var y = 0; y < h; y += step) {
          for (var x = 0; x < w; x += step) {
            var i = (y * w + x) * 4;
            out.push(d[i], d[i + 1], d[i + 2]);
          }
        }
        return out;
      } catch (e) {
        return [];
      }
    }
  };

  /* ---- 走起来 ---- */
  canvas.setAttribute('tabindex', '0');
  canvas.focus();
  poll();
  setInterval(poll, 500);
  setInterval(flush, 120);
  // 一会儿没有新画面：说出来，别让人以为还活着。
  setInterval(function () {
    if (lastFrameAt && Date.now() - lastFrameAt > 5000) setDot('wait');
  }, 1000);
})();
