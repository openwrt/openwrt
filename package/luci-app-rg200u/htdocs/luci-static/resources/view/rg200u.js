'use strict';

'require view';
'require fs';
'require ui';

var CTL = '/usr/bin/rg200u-ctl';

function row(label, value) {
	return E('div', { 'class': 'cbi-value' }, [
		E('label', { 'class': 'cbi-value-title' }, label),
		E('div', { 'class': 'cbi-value-field' }, value == null || value === '' ? '—' : value)
	]);
}

function rowFor(label, input) {
	return E('div', { 'class': 'cbi-value' }, [
		E('label', { 'class': 'cbi-value-title' }, label),
		E('div', { 'class': 'cbi-value-field' }, input)
	]);
}

function noticeAfter(btn, args, opts) {
	opts = opts || {};

	if (opts.confirm && !window.confirm(opts.confirm))
		return;

	if (btn)
		btn.disabled = true;

	fs.exec(CTL, args).then(function(res) {
		var ok = res && res.code === 0;
		var msg = ((res && (res.stdout || res.stderr)) || (ok ? _('操作成功') : _('操作失败'))).trim();

		if (ok && opts.success)
			msg = opts.success + (msg ? '\n' + msg : '');

		ui.addNotification(null,
			E('p', { 'style': 'white-space: pre-wrap; word-break: break-word;' }, msg),
			ok ? 'info' : 'error');

		if (btn)
			btn.disabled = false;

		if (ok && opts.reload !== false)
			window.setTimeout(function() { window.location.reload(); }, 1500);
	}, function(err) {
		if (btn)
			btn.disabled = false;

		ui.addNotification(null, E('p', String(err && err.message || err)), 'error');
	});
}

return view.extend({
	load: function() {
		return fs.exec(CTL, [ 'status' ]).then(function(res) {
			var text = res && res.stdout ? res.stdout.trim() : '';

			try {
				return JSON.parse(text);
			}
			catch (e) {
				return {
					available: false,
					error: (res && res.stderr ? res.stderr.trim() : '') || _('无法读取 RG200U-CN 状态')
				};
			}
		}, function(err) {
			return {
				available: false,
				error: String(err && err.message || err)
			};
		});
	},

	render: function(status) {
		status = status || {};

		var simNames = {
			ready: '就绪',
			absent: '未检测到 SIM 卡',
			pin: '需要 SIM PIN',
			puk: '需要 SIM PUK',
			failure: 'SIM 卡异常',
			unknown: '未知'
		};

		var connText = status.connected
			? '已获取地址'
			: (status.registered ? '已注册，等待获取地址' : '未连接');

		var signalText = status.signal_dbm || '—';
		if (status.csq)
			signalText += (signalText != '—' ? ' ' : '') + '（CSQ ' + status.csq + '）';

		var networkText = status.network_type || '—';
		if (status.band)
			networkText += ' / ' + status.band;

		var statusRows = [];

		if (!status.available) {
			statusRows.push(E('div', { 'class': 'alert-message warning' },
				status.error || _('未检测到 RG200U-CN 模块')));
		}
		else {
			statusRows.push(row(_('模块型号'), status.model));
			statusRows.push(row(_('固件版本'), status.revision));
			statusRows.push(row(_('IMEI'), status.imei));
			statusRows.push(row(_('SIM 卡'), simNames[status.sim] || status.sim || _('未知')));
			statusRows.push(row(_('注册状态'), status.registered ? _('已注册') : _('未注册')));
			statusRows.push(row(_('运营商'), status.operator));
			statusRows.push(row(_('网络类型 / 频段'), networkText));
			statusRows.push(row(_('信号强度'), signalText));
			statusRows.push(row(_('详细信号 (QCSQ)'), status.qcsq));
			statusRows.push(row(_('当前 APN'), status.apn || _('未设置（使用模块默认配置）')));
			statusRows.push(row(_('拨号状态'), connText + (status.qnetdevctl ? '（QNETDEVCTL: ' + status.qnetdevctl + '）' : '')));
			statusRows.push(row(_('IPv4 地址'), status.ipv4));
			statusRows.push(row(_('IPv6 地址'), status.ipv6));
			statusRows.push(row(_('数据网卡'), status.data_dev ? status.data_dev + '（' + (status.data_driver || '—') + '）' : '—'));
			statusRows.push(row(_('USB 模式'), status.usb_name && status.usb_name != '未知' ? status.usb_name + '（' + (status.usb_mode || '?') + '）' : _('未知')));
			statusRows.push(row(_('NAT 模式'), status.nat_name && status.nat_name != '未知' ? status.nat_name + '（' + (status.nat_mode || '?') + '）' : _('未知')));
			statusRows.push(row(_('AT 端口'), status.at_port));
		}

		var refreshBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-neutral',
			'click': function() { window.location.reload(); }
		}, _('刷新状态'));

		var dialBtn, disconnectBtn, rebootBtn;

		dialBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-apply',
			'click': function() {
				noticeAfter(dialBtn, [ 'dial' ], { confirm: _('发送拨号指令并启用自动拨号？') });
			}
		}, _('拨号连接'));

		disconnectBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-reset',
			'click': function() {
				noticeAfter(disconnectBtn, [ 'disconnect' ]);
			}
		}, _('断开连接'));

		rebootBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-reset',
			'click': function() {
				noticeAfter(rebootBtn, [ 'reboot-modem' ], {
					confirm: _('重启 RG200U-CN 会暂时中断蜂窝网络，确定继续？'),
					reload: false
				});
			}
		}, _('重启模块'));

		var apnInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'value': status.apn || '',
			'placeholder': '例如 cmnet、3gnet、ctnet',
			'style': 'width: 100%;'
		});

		var userInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'value': status.username || '',
			'placeholder': _('通常留空'),
			'style': 'width: 100%;'
		});

		var passInput = E('input', {
			'type': 'password',
			'class': 'cbi-input-text',
			'value': '',
			'placeholder': status.has_password ? _('已保存（留空保持不变）') : _('通常留空'),
			'autocomplete': 'new-password',
			'style': 'width: 100%;'
		});

		var authSelect = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': '0' }, _('无鉴权')),
			E('option', { 'value': '1' }, 'PAP'),
			E('option', { 'value': '2' }, 'CHAP'),
			E('option', { 'value': '3' }, _('PAP 或 CHAP'))
		]);
		authSelect.value = String(status.auth || '0');

		var cidInput = E('input', {
			'type': 'number',
			'class': 'cbi-input-text',
			'min': '1',
			'max': '16',
			'value': String(status.cid || '1'),
			'style': 'width: 6em;'
		});

		var saveApnBtn;

		saveApnBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-apply',
			'click': function() {
				var pass = passInput.value;

				if (pass === '')
					pass = '__KEEP__';

				noticeAfter(saveApnBtn, [
					'set-apn',
					apnInput.value.trim(),
					userInput.value.trim(),
					pass,
					authSelect.value,
					cidInput.value
				]);
			}
		}, _('保存并应用 APN'));

		var usbModeNames = {
			'1': 'ecm',
			'2': 'mbim',
			'3': 'rndis',
			'5': 'ncm'
		};

		var usbSelect = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'ncm' }, 'NCM（推荐）'),
			E('option', { 'value': 'ecm' }, 'ECM'),
			E('option', { 'value': 'rndis' }, 'RNDIS'),
			E('option', { 'value': 'mbim' }, 'MBIM')
		]);
		usbSelect.value = usbModeNames[String(status.usb_mode || '')] || 'ncm';

		var applyUsbBtn;

		applyUsbBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-apply',
			'click': function() {
				noticeAfter(applyUsbBtn, [ 'set-usbnet', usbSelect.value ], {
					confirm: _('更改 USB 模式会重建 USB 网卡，需要重启模块后生效。继续？')
				});
			}
		}, _('应用 USB 模式'));

		var natModeNames = {
			'0': 'nic',
			'1': 'router',
			'2': 'bridge'
		};

		var natSelect = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'nic' }, _('网卡模式（推荐）')),
			E('option', { 'value': 'router' }, _('路由模式')),
			E('option', { 'value': 'bridge' }, _('网桥模式'))
		]);
		natSelect.value = natModeNames[String(status.nat_mode || '')] || 'nic';

		var applyNatBtn;

		applyNatBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-apply',
			'click': function() {
				noticeAfter(applyNatBtn, [ 'set-nat', natSelect.value ], {
					confirm: _('更改 NAT 模式需要重启模块后生效。继续？')
				});
			}
		}, _('应用 NAT 模式'));

		var atInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'placeholder': 'AT+CSQ',
			'style': 'flex: 1; min-width: 12em;'
		});

		var atOutput = E('pre', {
			'style': 'white-space: pre-wrap; word-break: break-all; min-height: 4em; margin: .5em 0 0; padding: .6em; background: rgba(0,0,0,.08);'
		}, _('等待发送 AT 指令...'));

		var atBtn;

		function sendAt() {
			var command = atInput.value.trim();

			if (!command) {
				ui.addNotification(null, E('p', _('请输入 AT 指令')), 'warning');
				return;
			}

			atBtn.disabled = true;
			atOutput.textContent = _('正在等待模块响应...');

			fs.exec(CTL, [ 'at', command ]).then(function(res) {
				atBtn.disabled = false;
				atOutput.textContent = ((res && (res.stdout || res.stderr)) || _('无返回')).trim();
			}, function(err) {
				atBtn.disabled = false;
				atOutput.textContent = String(err && err.message || err);
			});
		}

		atInput.addEventListener('keydown', function(ev) {
			if (ev.key === 'Enter') {
				ev.preventDefault();
				sendAt();
			}
		});

		atBtn = E('button', {
			'type': 'button',
			'class': 'btn cbi-button cbi-button-action',
			'click': sendAt
		}, _('发送'));

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, 'RG200U-CN 5G ' + _('模块管理')),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('模块状态')),
				E('div', { 'class': 'cbi-section-node' }, statusRows),
				E('div', { 'class': 'cbi-value' }, [
					E('div', { 'class': 'cbi-value-field' }, [
						refreshBtn,
						' ',
						dialBtn,
						' ',
						disconnectBtn,
						' ',
						rebootBtn
					])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('APN 设置')),
				E('div', { 'class': 'cbi-section-node' }, [
					rowFor(_('APN'), apnInput),
					rowFor(_('用户名'), userInput),
					rowFor(_('密码'), passInput),
					rowFor(_('鉴权方式'), authSelect),
					rowFor(_('CID'), cidInput),
					E('div', { 'class': 'cbi-value' }, [
						E('div', { 'class': 'cbi-value-field' }, saveApnBtn)
					])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('USB 与 NAT 模式')),
				E('div', { 'class': 'cbi-section-node' }, [
					rowFor(_('USB 模式'), usbSelect),
					E('div', { 'class': 'cbi-value' }, [
						E('div', { 'class': 'cbi-value-field' }, applyUsbBtn)
					]),
					rowFor(_('NAT 模式'), natSelect),
					E('div', { 'class': 'cbi-value' }, [
						E('div', { 'class': 'cbi-value-field' }, applyNatBtn)
					]),
					E('div', { 'class': 'cbi-value' }, [
						E('div', { 'class': 'cbi-value-field' },
							E('small', {}, _('模式修改后需点击“重启模块”才会生效。NCM/ECM/RNDIS 模式下固件会自动将数据网卡绑定为 DHCP 接口。')))
					])
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('AT 调试')),
				E('div', { 'class': 'cbi-section-node' }, [
					E('div', { 'style': 'display: flex; gap: .5em; align-items: center;' }, [ atInput, atBtn ]),
					atOutput
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
