#!/usr/bin/ucode
// oatprsync - client for the modem-side OatpRsyncApi / CmdAgent services.
//
// Apache Thrift strict binary protocol over raw TCP, multiplexed
// service name prefix, no framed transport.  The IDL schema is
// declared as data below; a generic codec encodes/decodes by schema.
//
// Usage:
//   oatprsync -g host[:port] local remote   download
//   oatprsync -p host[:port] local remote   upload
//   oatprsync -d host[:port] remote         unlink
//   oatprsync -l host[:port] remote         list directory
//   oatprsync -e host[:port] command        execute via CmdAgent
//   oatprsync -s host[:port]                rsync_sync
//   oatprsync -H host[:port]                heartbeat daemon (SysDaemon)

import * as socket from 'socket';
import * as struct from 'struct';
import * as fs from 'fs';

const CHUNK = 32768;
const MAX_FIELD = 1048576;
const MAX_DOWNLOAD = 32 * 1024 * 1024;
const TIMEOUT_SEC = 5;

const PORT_RSYNC = 20208;       // OatpRsyncApi
const PORT_CMDAGENT = 21666;    // message / CmdAgent
const PORT_SYSD = 19888;        // message / SysDaemon (heartbeat)

// rsync_open flags/mode (Linux values; modem is armv7l).
const O_RDONLY = 0;
const O_WRONLY = 1, O_CREAT = 0o100, O_TRUNC = 0o1000;
const OPEN_MODE = 0o666;

const HB_SESSION_ID = 424242;
const HB_INTERVAL_MS = 10000;

// ---------------------------------------------------------------------
// Schema.  A struct type maps field id to [name, type];
// a list type is ['list', element type].
// ---------------------------------------------------------------------

const OpenResult    = { '1': ['status', 'i32'], '2': ['fd', 'i32'] };
const CloseResult   = { '1': ['status', 'i32'] };
const ReadResult    = { '1': ['status', 'i32'], '2': ['data', 'binary'] };
const WriteResult   = { '1': ['status', 'i32'], '2': ['written', 'i32'] };
const DirEntry      = { '1': ['type', 'i32'],   '2': ['name', 'string'] };
const ListDirResult = { '1': ['status', 'i32'],
                        '2': ['entries', ['list', DirEntry]] };

const SERVICES = {
	OatpRsyncApi: {
		rsync_open: {
			args: { '1': ['path', 'string'], '2': ['flags', 'i32'],
			        '3': ['mode', 'i32'] },
			result: OpenResult,
		},
		rsync_close: {
			args: { '1': ['fd', 'i32'] },
			result: CloseResult,
		},
		rsync_read: {
			args: { '1': ['fd', 'i32'], '2': ['offset', 'i32'],
			        '3': ['size', 'i32'] },
			result: ReadResult,
		},
		rsync_write: {
			args: { '1': ['fd', 'i32'], '2': ['offset', 'i32'],
			        '3': ['data', 'binary'] },
			result: WriteResult,
		},
		rsync_unlink: {
			args: { '1': ['path', 'string'] },
			result: 'i32',
		},
		rsync_listdir: {
			args: { '1': ['path', 'string'] },
			result: ListDirResult,
		},
		rsync_sync: {
			args: {},
			result: 'i32',
		},
	},
	message: {
		MsgSendAndRecieve: {
			args: { '1': ['request', 'string'] },
			result: 'string',
		},
	},
};

// ---------------------------------------------------------------------
// Generic Thrift binary codec.
// ---------------------------------------------------------------------

const T_STOP = 0, T_I32 = 8, T_STRING = 11, T_STRUCT = 12, T_LIST = 15;

// Message headers, signed because struct.pack('>i') rejects
// the unsigned forms.
const T_CALL = -2147418111;     // 0x80010001
const T_REPLY = -2147418110;    // 0x80010002
const SEQID = 0;

function wire_type(type) {
	if (type == 'i32') return T_I32;
	if (type == 'string' || type == 'binary') return T_STRING;
	if (type[0] == 'list') return T_LIST;
	return T_STRUCT;
}

function encode_value(type, v) {
	if (type == 'i32')
		return struct.pack('>i', v);

	if (type == 'string' || type == 'binary')
		return struct.pack('>i', length(v)) + v;

	if (type[0] == 'list') {
		let out = struct.pack('>Bi', wire_type(type[1]), length(v));

		for (let item in v)
			out += encode_value(type[1], item);

		return out;
	}

	let out = '';

	for (let fid in type) {
		let name = type[fid][0], ftype = type[fid][1];

		if (v[name] != null)
			out += struct.pack('>Bh', wire_type(ftype), int(fid))
				+ encode_value(ftype, v[name]);
	}

	return out + chr(T_STOP);
}

function reader(sock) {
	let buf = '';

	function read(n) {
		while (length(buf) < n) {
			let chunk = sock.recv(n - length(buf));

			if (!chunk)
				die('connection closed');

			buf += chunk;
		}

		let out = substr(buf, 0, n);
		buf = substr(buf, n);
		return out;
	}

	function read_len() {
		let n = struct.unpack('>i', read(4))[0];

		if (n < 0 || n > MAX_FIELD)
			die('invalid field length ' + n);

		return n;
	}

	function decode(type) {
		if (type == 'i32')
			return struct.unpack('>i', read(4))[0];

		if (type == 'string' || type == 'binary')
			return read(read_len());

		if (type[0] == 'list') {
			read(1);
			let items = [];

			for (let n = read_len(); n > 0; n--)
				push(items, decode(type[1]));

			return items;
		}

		let out = {};

		for (;;) {
			let ft = ord(read(1));

			if (ft == T_STOP)
				return out;

			let fid = struct.unpack('>h', read(2))[0];
			let field = type[fid];

			if (field)
				out[field[0]] = decode(field[1]);
			else
				skip(ft);
		}
	}

	function skip(t) {
		if (t == T_I32)
			read(4);
		else if (t == T_STRING)
			read(read_len());
		else if (t == T_STRUCT) {
			for (;;) {
				let ft = ord(read(1));

				if (ft == T_STOP)
					return;

				read(2);
				skip(ft);
			}
		}
		else if (t == T_LIST) {
			let elem = ord(read(1));

			for (let n = read_len(); n > 0; n--)
				skip(elem);
		}
		else
			die('unsupported thrift type ' + t);
	}

	return { read, read_len, decode };
}

function client(host, port, service) {
	let sock = socket.connect(host, port, null, TIMEOUT_SEC * 1000);

	if (!sock)
		die('connect failed: ' + socket.error());

	sock.setopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO,
		{ sec: TIMEOUT_SEC, usec: 0 });
	sock.setopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO,
		{ sec: TIMEOUT_SEC, usec: 0 });

	let r = reader(sock);
	let methods = SERVICES[service];

	function call(method, args) {
		let spec = methods[method];
		let name = service + ':' + method;
		let req = struct.pack('>i', T_CALL)
			+ struct.pack('>i', length(name)) + name
			+ struct.pack('>i', SEQID)
			+ encode_value(spec.args, args || {});

		if (sock.send(req) != length(req))
			die('send failed');

		let header = struct.unpack('>i', r.read(4))[0];

		if (header != T_REPLY)
			die(sprintf('unexpected reply header %#x', header));

		let reply_name = r.read(r.read_len());

		if (reply_name != method)
			die('reply for ' + reply_name + ', expected ' + method);

		r.read(4);
		return r.decode({ '0': ['result', spec.result] }).result;
	}

	return { call, close: () => sock.close() };
}

// ---------------------------------------------------------------------
// CLI.
// ---------------------------------------------------------------------

function check_status(status, what) {
	if (status != 0)
		die(what + ' failed: status=' + status);
}

function remote_open(c, path, flags) {
	let r = c.call('rsync_open', { path, flags, mode: OPEN_MODE });

	check_status(r.status, 'rsync_open');
	return r.fd;
}

function remote_close(c, fd) {
	check_status(c.call('rsync_close', { fd }).status, 'rsync_close');
}

let ops = {
	get: function(c, local_path, remote) {
		let fd = remote_open(c, remote, O_RDONLY);
		let out = fs.open(local_path, 'w');

		if (!out)
			die('cannot open ' + local_path + ': ' + fs.error());

		let total = 0;

		for (;;) {
			let r = c.call('rsync_read',
				{ fd, offset: -1, size: CHUNK });

			check_status(r.status, 'rsync_read');

			if (!length(r.data))
				break;

			total += length(r.data);

			if (total > MAX_DOWNLOAD)
				die('download too large');

			if (out.write(r.data) != length(r.data))
				die('write failed: ' + fs.error());
		}

		if (!out.flush())
			die('flush failed: ' + fs.error());

		out.close();
		remote_close(c, fd);
		return 0;
	},

	put: function(c, local_path, remote) {
		let input = fs.open(local_path, 'r');

		if (!input)
			die('cannot open ' + local_path + ': ' + fs.error());

		let fd = remote_open(c, remote, O_WRONLY | O_CREAT | O_TRUNC);

		for (;;) {
			let data = input.read(CHUNK);

			if (!length(data))
				break;

			let r = c.call('rsync_write', { fd, offset: -1, data });

			check_status(r.status, 'rsync_write');

			if (r.written != length(data))
				die('short write: ' + r.written);
		}

		input.close();
		remote_close(c, fd);
		return 0;
	},

	delete: function(c, remote) {
		check_status(c.call('rsync_unlink', { path: remote }),
			'rsync_unlink');
		return 0;
	},

	list: function(c, remote) {
		let r = c.call('rsync_listdir', { path: remote });

		check_status(r.status, 'rsync_listdir');

		for (let entry in r.entries)
			print(entry.name, '\n');

		return 0;
	},

	sync: function(c) {
		check_status(c.call('rsync_sync'), 'rsync_sync');
		return 0;
	},

	exec: function(c, command) {
		let request = sprintf('%J', {
			ApiName: 'ExecCmd',
			RequestBody: command,
			ServiceName: 'CmdAgent',
		});
		let reply = json(c.call('MsgSendAndRecieve', { request }));
		let status = int(reply.ResponseBody);

		if (status < 0)
			return 1;

		return (status > 255) ? 255 : status;
	},
	// CKB01 heartbeat: SysDaemon force-reboots the board unless it
	// receives HeartBeatSignal periodically.  Runs forever;
	// failures are logged and retried.
	heartbeat: function(host, port) {
		let request = sprintf('%J', {
			ApiName: 'HeartBeatSignal',
			RequestBody: sprintf('%J', {
				ServProcName: 'service_daemon',
				SessionId: HB_SESSION_ID,
			}),
			ServiceName: 'SysDaemon',
		});

		for (;;) {
			try {
				let c = client(host, port, 'message');
				let reply = json(c.call('MsgSendAndRecieve',
					{ request }));

				c.close();

				if (reply.ErrorCode != 0)
					warn('heartbeat failed: ErrorCode=',
						reply.ErrorCode, '\n');
			}
			catch (e) {
				warn('heartbeat failed: ', e, '\n');
			}

			sleep(HB_INTERVAL_MS);
		}
	},
};

function usage() {
	warn('Usage:\n' +
		'  oatprsync -g host[:port] local remote\n' +
		'  oatprsync -p host[:port] local remote\n' +
		'  oatprsync -d host[:port] remote\n' +
		'  oatprsync -l host[:port] remote\n' +
		'  oatprsync -e host[:port] command\n' +
		'  oatprsync -s host[:port]\n' +
		'  oatprsync -H host[:port]\n');
}

let need = { '-g': 3, '-p': 3, '-d': 2, '-l': 2, '-e': 2, '-s': 1, '-H': 1 };
let op = ARGV[0];

if (!need[op] || length(ARGV) != need[op] + 1) {
	usage();
	exit(2);
}

let m = match(ARGV[1], /^(.+):([0-9]+)$/);
let host = m ? m[1] : ARGV[1];
let port = m ? int(m[2]) : (op == '-e' ? PORT_CMDAGENT : op == '-H' ? PORT_SYSD : PORT_RSYNC);

try {
	if (op == '-H')
		ops.heartbeat(host, port);

	let c = client(host, port, op == '-e' ? 'message' : 'OatpRsyncApi');
	let rc;

	if (op == '-g') rc = ops.get(c, ARGV[2], ARGV[3]);
	else if (op == '-p') rc = ops.put(c, ARGV[2], ARGV[3]);
	else if (op == '-d') rc = ops.delete(c, ARGV[2]);
	else if (op == '-l') rc = ops.list(c, ARGV[2]);
	else if (op == '-s') rc = ops.sync(c);
	else if (op == '-e') rc = ops.exec(c, ARGV[2]);

	c.close();
	exit(rc);
}
catch (e) {
	warn(e, '\n');
	exit(1);
}
