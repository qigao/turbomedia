const form = document.querySelector('#join');
const connectButton = document.querySelector('#connect');
const leaveButton = document.querySelector('#leave');
const muteButton = document.querySelector('#mute');
const status = document.querySelector('#status');
const conference = document.querySelector('#conference');
const members = document.querySelector('#members');
const localPreview = document.querySelector('#local');

const MAX_PARTICIPANTS = 4;
const MAX_MESSAGE_BYTES = 65_536;
const JOIN_TIMEOUT_MS = 12_000;
const PEER_TIMEOUT_MS = 30_000;
const MEMBERSHIP_REFRESH_MS = 15_000;
const ROUTE_REFRESH_MS = 2_000;
const encoder = new TextEncoder();
let active;

function readConfiguration(data) {
  const url = new URL(data.get('signalingUrl'));
  const loopback = ['127.0.0.1', 'localhost', '[::1]'].includes(url.hostname);
  if ((url.protocol !== 'wss:' && !(url.protocol === 'ws:' && loopback)) ||
      url.username || url.password || url.search || url.hash) {
    throw new Error('Use a WSS URL or a WS loopback URL.');
  }
  const room = data.get('room').trim();
  const peerId = data.get('peerId').trim();
  const token = data.get('token').trim();
  if (!room) throw new Error('Enter a room ID.');
  if ((!loopback || token || peerId) && (!peerId || !token)) {
    throw new Error('Enter both a peer ID and its signed join token.');
  }
  const iceServers = [];
  const stun = data.get('stunUrl').trim();
  const turn = data.get('turnUrl').trim();
  const username = data.get('turnUser').trim();
  const credential = data.get('turnCredential');
  if (stun) {
    if (!/^stuns?:[^\s]+$/i.test(stun)) throw new Error('Enter a STUN URL.');
    iceServers.push({ urls: stun });
  }
  if (turn || username || credential) {
    if (!/^turns?:[^\s]+$/i.test(turn) || !username || !credential) {
      throw new Error('Enter a TURN URL, username and credential.');
    }
    iceServers.push({ urls: turn, username, credential });
  }
  return { url: url.href, room, peerId, token, iceServers, camera: data.has('camera') };
}

function send(call, message) {
  if (active !== call || call.socket.readyState !== WebSocket.OPEN) return false;
  const json = JSON.stringify(message);
  if (encoder.encode(json).length + call.socket.bufferedAmount > MAX_MESSAGE_BYTES) {
    leave(call, 'Signaling buffer exhausted.');
    return false;
  }
  call.socket.send(json);
  return true;
}

function owns(call, peer) {
  return active === call && call.peers.get(peer.id) === peer && !peer.abort.signal.aborted;
}

function closePeer(peer) {
  clearTimeout(peer.timer);
  peer.abort.abort();
  peer.pc.close();
  peer.video.srcObject = null;
}

function failPeer(call, peer, message) {
  if (!owns(call, peer)) return;
  closePeer(peer);
  peer.status.textContent = message;
}

function removePeer(call, id) {
  const peer = call.peers.get(id);
  if (peer) {
    call.peers.delete(id);
    closePeer(peer);
    peer.row.remove();
  }
}

function leave(call, message) {
  if (active !== call) return;
  active = null;
  clearTimeout(call.joinTimer);
  clearInterval(call.refreshTimer);
  clearInterval(call.routeTimer);
  call.config.token = '';
  call.config.iceServers = [];
  call.socket?.close();
  for (const id of call.peers.keys()) removePeer(call, id);
  for (const track of call.capture?.getTracks() ?? []) track.stop();
  localPreview.srcObject = null;
  conference.hidden = true;
  connectButton.disabled = false;
  muteButton.disabled = true;
  muteButton.textContent = 'Mute microphone';
  leaveButton.disabled = true;
  status.textContent = message;
}

function gatheringComplete(peer) {
  const { signal } = peer.abort;
  if (signal.aborted || peer.pc.iceGatheringState === 'complete') return Promise.resolve();
  return new Promise((resolve) => {
    function finish() {
      peer.pc.removeEventListener('icegatheringstatechange', check);
      signal.removeEventListener('abort', finish);
      resolve();
    }
    function check() {
      if (peer.pc.iceGatheringState === 'complete') finish();
    }
    peer.pc.addEventListener('icegatheringstatechange', check);
    signal.addEventListener('abort', finish, { once: true });
  });
}

function addLocalTracks(call, peer, offering) {
  for (const track of call.capture.getTracks()) peer.pc.addTrack(track, call.capture);
  if (offering && !call.capture.getVideoTracks().length) {
    peer.pc.addTransceiver('video', { direction: 'recvonly' });
  }
}

async function sendDescription(call, peer, type, description) {
  await peer.pc.setLocalDescription(description);
  await gatheringComplete(peer);
  if (!owns(call, peer)) return;
  peer.phase = type === 'offer' ? 'waiting-answer' : 'checking';
  send(call, { type, to: peer.id, sdp: peer.pc.localDescription.sdp });
}

async function offer(call, peer) {
  try {
    addLocalTracks(call, peer, true);
    const description = await peer.pc.createOffer();
    if (owns(call, peer)) await sendDescription(call, peer, 'offer', description);
  } catch {
    failPeer(call, peer, 'Could not create the media offer.');
  }
}

async function receiveDescription(call, type, id, sdp) {
  const peer = call.peers.get(id);
  if (!peer || !owns(call, peer) || typeof sdp !== 'string' ||
      peer.phase !== (type === 'offer' ? 'waiting-offer' : 'waiting-answer')) return;
  peer.phase = type === 'offer' ? 'answering' : 'checking';
  try {
    await peer.pc.setRemoteDescription({ type, sdp });
    if (type === 'answer' || !owns(call, peer)) return;
    addLocalTracks(call, peer, false);
    const answer = await peer.pc.createAnswer();
    if (owns(call, peer)) await sendDescription(call, peer, 'answer', answer);
  } catch {
    failPeer(call, peer, 'Could not negotiate media with this participant.');
  }
}

async function showRoute(call, peer) {
  if (!owns(call, peer) || peer.pc.connectionState !== 'connected' || peer.readingStats) return;
  peer.readingStats = true;
  try {
    const reports = await peer.pc.getStats();
    if (!owns(call, peer) || peer.pc.connectionState !== 'connected') return;
    const transport = [...reports.values()].find((report) =>
      report.type === 'transport' && report.selectedCandidatePairId);
    const pair = transport && reports.get(transport.selectedCandidatePairId);
    const local = pair && reports.get(pair.localCandidateId);
    const remote = pair && reports.get(pair.remoteCandidateId);
    if (local?.candidateType && remote?.candidateType) {
      peer.status.textContent = local.candidateType === 'relay' || remote.candidateType === 'relay' ?
        'Connected via TURN' : 'Direct connection';
    }
  } catch {
    // Transport statistics are optional while a peer is closing.
  } finally {
    peer.readingStats = false;
  }
}

function addPeer(call, id) {
  if (typeof id !== 'string' || !id || id.length > 128 || id === call.self || call.peers.has(id)) return;
  if (call.peers.size >= MAX_PARTICIPANTS - 1) return;
  // Both pages use the same ordering, so exactly one side creates the offer.
  const offering = call.self < id;
  const pc = new RTCPeerConnection({ iceServers: call.config.iceServers });
  const row = document.createElement('article');
  const name = document.createElement('p');
  const connectionStatus = document.createElement('p');
  const video = document.createElement('video');
  const stream = new MediaStream();
  name.textContent = id;
  connectionStatus.textContent = 'Connecting';
  video.setAttribute('aria-label', `Media from ${id}`);
  video.autoplay = video.playsInline = video.controls = true;
  video.srcObject = stream;
  row.append(name, video, connectionStatus);
  members.append(row);
  const peer = { id, pc, row, video, status: connectionStatus, abort: new AbortController(),
    phase: offering ? 'offering' : 'waiting-offer' };
  call.peers.set(id, peer);
  peer.timer = setTimeout(() => failPeer(call, peer, 'Media connection timed out.'), PEER_TIMEOUT_MS);
  pc.ontrack = ({ track }) => {
    if (owns(call, peer)) stream.addTrack(track);
  };
  pc.onconnectionstatechange = () => {
    if (!owns(call, peer)) return;
    switch (pc.connectionState) {
      case 'connected':
        clearTimeout(peer.timer);
        peer.status.textContent = 'Connected';
        void showRoute(call, peer);
        break;
      case 'disconnected':
        peer.status.textContent = 'Media interrupted';
        break;
      case 'failed':
        failPeer(call, peer, 'Media connection failed.');
        break;
    }
  };
  if (offering) void offer(call, peer);
}

function syncPeers(call, peers) {
  if (!Array.isArray(peers) || !peers.includes(call.self)) {
    leave(call, 'Invalid conference membership.');
    return;
  }
  // Signaling lists peers in join order. A larger server limit must leave
  // the links between the first four members intact.
  const admitted = peers.slice(0, MAX_PARTICIPANTS);
  if (!admitted.includes(call.self)) {
    leave(call, `Mesh conferences support up to ${MAX_PARTICIPANTS} participants.`);
    return;
  }
  const present = new Set(admitted);
  for (const id of call.peers.keys()) {
    if (!present.has(id)) removePeer(call, id);
  }
  for (const id of present) addPeer(call, id);
}

function handleMessage(call, data) {
  if (active !== call) return;
  const message = JSON.parse(data);
  if (message.type === 'error') {
    if (call.self && message.error === 'Peer not available in room') {
      send(call, { type: 'list-peers' });
    } else {
      leave(call, message.error || 'Signaling rejected the request.');
    }
    return;
  }
  if (message.type === 'kicked') {
    leave(call, 'You were removed from the conference.');
    return;
  }
  if (message.type === 'joined' && !call.self) {
    if (message.room !== call.config.room || typeof message.peerId !== 'string' || !message.peerId ||
        (call.config.peerId && call.config.peerId !== message.peerId)) {
      leave(call, 'Signaling did not confirm the requested identity.');
      return;
    }
    call.self = message.peerId;
    clearTimeout(call.joinTimer);
    status.textContent = `Joined ${call.config.room}`;
    call.refreshTimer = setInterval(() => send(call, { type: 'list-peers' }), MEMBERSHIP_REFRESH_MS);
    call.routeTimer = setInterval(() => {
      for (const peer of call.peers.values()) void showRoute(call, peer);
    }, ROUTE_REFRESH_MS);
    return;
  }
  if (!call.self) return;
  switch (message.type) {
    case 'peers': syncPeers(call, message.peers); break;
    case 'peer-joined': addPeer(call, message.peerId); break;
    case 'peer-left': removePeer(call, message.peerId); break;
    case 'offer':
    case 'answer': void receiveDescription(call, message.type, message.from, message.sdp); break;
  }
}

async function join(call) {
  try {
    const capture = await navigator.mediaDevices.getUserMedia({
      audio: true, video: call.config.camera ? { width: { ideal: 640, max: 640 },
        height: { ideal: 360, max: 360 }, frameRate: { ideal: 20, max: 20 } } : false
    });
    if (active !== call) {
      for (const track of capture.getTracks()) track.stop();
      return;
    }
    call.capture = capture;
    localPreview.hidden = !capture.getVideoTracks().length;
    localPreview.srcObject = capture;
    conference.hidden = false;
    muteButton.disabled = false;
    status.textContent = 'Connecting to signaling';
    const socket = call.socket = new WebSocket(call.config.url);
    call.joinTimer = setTimeout(() => leave(call, 'Signaling join timed out.'), JOIN_TIMEOUT_MS);
    socket.onopen = () => {
      const message = { type: 'join', room: call.config.room };
      if (call.config.token) Object.assign(message, { peer_id: call.config.peerId, token: call.config.token });
      call.config.token = '';
      send(call, message);
    };
    socket.onmessage = ({ data }) => {
      try {
        if (typeof data !== 'string' || encoder.encode(data).length > MAX_MESSAGE_BYTES) throw new Error();
        handleMessage(call, data);
      } catch {
        leave(call, 'Invalid signaling message.');
      }
    };
    socket.onerror = () => leave(call, 'Could not connect to signaling.');
    socket.onclose = () => leave(call, 'Signaling connection closed.');
  } catch {
    leave(call, 'Could not start the conference. Check camera and microphone access.');
  }
}

form.addEventListener('submit', (event) => {
  event.preventDefault();
  if (active) return;
  try {
    active = { config: readConfiguration(new FormData(form)), peers: new Map() };
    form.elements.token.value = '';
    form.elements.turnCredential.value = '';
    connectButton.disabled = true;
    leaveButton.disabled = false;
    status.textContent = 'Waiting for media permission';
    void join(active);
  } catch (error) {
    status.textContent = error.message;
  }
});

muteButton.addEventListener('click', () => {
  const track = active?.capture?.getAudioTracks()[0];
  if (!track) return;
  track.enabled = !track.enabled;
  muteButton.textContent = track.enabled ? 'Mute microphone' : 'Unmute microphone';
});

leaveButton.addEventListener('click', () => {
  if (active) leave(active, 'Left the conference.');
});

window.addEventListener('pagehide', () => {
  if (active) leave(active, 'Left the conference.');
});
