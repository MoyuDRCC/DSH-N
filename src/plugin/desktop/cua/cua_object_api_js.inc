R"JS(
function createCuaApi(dispatch) {
  const call = (method, params, options) => {
    const merged = { ...params };
    if (options) {
      for (const [key, value] of Object.entries(options)) {
        if (value !== undefined) merged[key] = value;
      }
    }
    return dispatch({ method, params: merged });
  };
  const objects = createCuaObjects(call);
  const api = {
    async getCapabilities() {
      return await call('getCapabilities', {});
    },
    async listApps() {
      const rows = await call('listApps', {});
      return rows.map(({ id, name, bundleId, ...state }) => {
        const selector = id !== undefined && id !== null
          ? id
          : (bundleId || (state.isRunning && state.pid !== undefined ? String(state.pid) : name));
        return { id: selector, displayName: name, ...state };
      });
    },
    async findApps(query) {
      return await call('findApps', { query });
    },
    async getState() {
      return { apps: await api.listApps(), browsers: [] };
    },
    async getApp(selector) {
      const current = await api.getCapabilities();
      const result = await call('getApp', { selector });
      return objects.createCuaApp(result.appHandle, current);
    },
  };
  return api;
}

function createCuaObjects(call) {
  const observed = new Map();

  function currentSnapshot(appHandle) {
    const current = observed.get(appHandle);
    if (current === undefined) throw new Error('Read getAccessibilityTree before using this surface');
    return current.snapshotId;
  }

  function coordinateParams(appHandle, windowId) {
    const current = observed.get(appHandle);
    return current !== undefined && (current.windowId === undefined || current.windowId === windowId)
      ? { snapshotId: current.snapshotId }
      : {};
  }

  function createCuaSurface(target, capabilities, paramsFor, requireAccessibility, requireKeyboard) {
    const scopedCall = (method, params, options) => call(method, paramsFor(params), options);
    const action = async (method, params, options) => await scopedCall(method, params, options);
    function systemInputOptions(method, useSystemInput) {
      if (useSystemInput !== undefined && !capabilities.systemInput) {
        throw new Error(method + ' useSystemInput: not accepted for these arguments');
      }
      return { useSystemInput };
    }
    const elementParams = () => ({ snapshotId: currentSnapshot(target.appHandle) });
    const surface = {
      async show() {
        return await scopedCall('show', {});
      },
      async getAccessibilityTree(options) {
        requireAccessibility();
        observed.delete(target.appHandle);
        const params = {};
        if (options && options.maxElements !== undefined) params.maxElements = options.maxElements;
        if (options && options.maxDepth !== undefined) params.maxDepth = options.maxDepth;
        if (options && options.includeMenus !== undefined) params.includeMenus = options.includeMenus;
        if (options && options.details !== undefined) params.details = options.details;
        if (options && options.showDiff !== undefined) params.showDiff = options.showDiff;
        const state = await scopedCall('getState', params);
        if (state.appHandle !== target.appHandle || state.windowId !== (target.windowId === undefined ? null : target.windowId)) {
          throw new Error('Native observation belongs to another application or window');
        }
        observed.set(target.appHandle, { snapshotId: state.snapshotId, windowId: target.windowId });
        return state.tree;
      },
      async listActions(elementId) {
        requireAccessibility();
        return await scopedCall('listActions', { ...elementParams(), elementId });
      },
      async getActionSchema(actionName) {
        return await call('getActionSchema', { action: actionName });
      },
      async performAction(elementId, actionName, argument) {
        requireAccessibility();
        const params = { ...elementParams(), elementId, action: actionName };
        if (argument !== undefined) params.argument = argument;
        return await action('performAction', params);
      },
      async invoke(elementId) {
        requireAccessibility();
        return await action('invoke', { ...elementParams(), elementId });
      },
      async setValue(elementId, value) {
        requireAccessibility();
        return await action('setValue', { ...elementParams(), elementId, value });
      },
      async selectText(elementId, text, options) {
        requireAccessibility();
        const params = { ...elementParams(), elementId, text };
        if (options && options.prefix !== undefined) params.prefix = options.prefix;
        if (options && options.suffix !== undefined) params.suffix = options.suffix;
        if (options && options.selectionType !== undefined) params.selectionType = options.selectionType;
        return await action('selectText', params);
      },
      async typeText(text) {
        requireKeyboard();
        return await action('typeText', { text });
      },
      async paste(text, options) {
        requireKeyboard();
        const params = { text };
        if (options && options.format !== undefined) params.format = options.format;
        return await action('paste', params);
      },
      async pressKey(key, modifiers = [], options) {
        requireKeyboard();
        return await action('pressKey', { key, modifiers: [...modifiers] }, systemInputOptions('pressKey', options && options.useSystemInput));
      },
      async sendKeyEvent(key, direction, options) {
        requireKeyboard();
        return await action('sendKeyEvent', { key, direction }, systemInputOptions('sendKeyEvent', options && options.useSystemInput));
      },
    };
    return { surface, call: scopedCall, action, elementParams, systemInputOptions };
  }

  function createCuaWindow(appHandle, windowId, capabilities) {
    const base = createCuaSurface(
      { appHandle, windowId },
      capabilities,
      (params) => ({ ...params, appHandle, windowId }),
      () => undefined,
      () => {
        if (!capabilities.keyboard.includes('window')) {
          throw new Error('Window-scoped keyboard input is not supported on current platform.');
        }
      },
    );
    return {
      ...base.surface,
      windowId,
      async getScreenshot() {
        const value = await base.call('screenshot', {});
        if (value === null || typeof value !== 'object' || Array.isArray(value)
            || typeof value.attachmentId !== 'string'
            || typeof value.path !== 'string' || typeof value.width !== 'number' || typeof value.height !== 'number') {
          throw new Error('The CUA program binding must return an Image for screenshots');
        }
        return value;
      },
      async mouseMove(targetPoint, options) {
        base.systemInputOptions('mouseMove', options && options.useSystemInput);
        if (options && options.moveBy) {
          if (typeof targetPoint === 'string') {
            throw new Error('mouseMove moveBy requires [dx, dy] and cannot use an element id');
          }
          if (options.relative !== undefined) {
            throw new Error('Using moveBy and relative together is not supported');
          }
          if (!Array.isArray(targetPoint) || targetPoint.length !== 2) {
            throw new Error('mouseMove moveBy requires [dx, dy]');
          }
          const dx = targetPoint[0];
          const dy = targetPoint[1];
          if (!Number.isInteger(dx) || !Number.isInteger(dy) ||
              dx < -2147483648 || dx > 2147483647 || dy < -2147483648 || dy > 2147483647) {
            throw new Error('mouseMove moveBy requires signed 32-bit integer [dx, dy]');
          }
          return await base.call('mouseMove', { x: dx, y: dy, moveBy: true },
                                 { useSystemInput: options.useSystemInput });
        }
        const rest = options ? { ...options } : undefined;
        if (rest) delete rest.moveBy;
        const relative = rest && rest.relative !== undefined ? { relative: rest.relative } : {};
        if (typeof targetPoint === 'string') {
          return await base.call('mouseMove', { ...base.elementParams(), elementId: targetPoint, ...relative }, rest);
        }
        const x = targetPoint[0];
        const y = targetPoint[1];
        return await base.call('mouseMove', { ...coordinateParams(appHandle, windowId), x, y, ...relative }, rest);
      },
      async toggleMouse(mouseButton, direction, options) {
        return await base.call('toggleMouse', { mouseButton, direction }, base.systemInputOptions('toggleMouse', options && options.useSystemInput));
      },
      async click(targetPoint, options) {
        const mouseButton = options && options.mouseButton !== undefined ? options.mouseButton : 'left';
        const clickCount = options && options.clickCount !== undefined ? options.clickCount : 1;
        if (mouseButton !== 'left' && clickCount !== 1) throw new Error('Only left double-click is supported');
        const modifiers = options && options.modifiers !== undefined ? { modifiers: [...options.modifiers] } : {};
        const hold = options && options.holdMs !== undefined ? { holdMs: options.holdMs } : {};
        const relative = options && options.relative !== undefined ? { relative: options.relative } : {};
        const input = base.systemInputOptions('click', options && options.useSystemInput);
        if (typeof targetPoint === 'string') {
          const params = {
            ...base.elementParams(), ...modifiers, ...hold, ...relative, elementId: targetPoint,
          };
          if (mouseButton !== 'left') params.mouseButton = mouseButton;
          if (clickCount !== 1) params.clickCount = clickCount;
          return await base.action('click', params, input);
        }
        const x = targetPoint[0];
        const y = targetPoint[1];
        return await base.action('click', {
          ...coordinateParams(appHandle, windowId), x, y, mouseButton, clickCount, ...modifiers, ...hold, ...relative,
        }, input);
      },
      async scroll(options) {
        if (!options || (options.deltaLinesX === 0 && options.deltaLinesY === 0)) {
          throw new Error('At least one scroll delta must be nonzero');
        }
        const params = {
          ...coordinateParams(appHandle, windowId),
          x: options.x, y: options.y, deltaLinesX: options.deltaLinesX, deltaLinesY: options.deltaLinesY,
        };
        if (options.relative !== undefined) params.relative = options.relative;
        return await base.action('scroll', params);
      },
      async drag(from, to, options) {
        const params = {
          ...coordinateParams(appHandle, windowId),
          fromX: from[0], fromY: from[1], toX: to[0], toY: to[1],
        };
        if (options && options.relative !== undefined) params.relative = options.relative;
        if (options && options.mouseButton !== undefined) params.mouseButton = options.mouseButton;
        if (options && options.modifiers !== undefined) params.modifiers = [...options.modifiers];
        return await base.call('drag', params, base.systemInputOptions('drag', options && options.useSystemInput));
      },
    };
  }

  function createCuaApp(appHandle, capabilities) {
    const base = createCuaSurface(
      { appHandle },
      capabilities,
      (params) => ({ ...params, appHandle }),
      () => {
        if (!capabilities.appLevelAccessibility) {
          throw new Error('Application-level accessibility is not supported on current platform; observe a window instead.');
        }
      },
      () => {
        if (!capabilities.keyboard.includes('app')) {
          throw new Error('App-scoped keyboard input is not supported on current platform.');
        }
      },
    );
    return {
      ...base.surface,
      appHandle,
      async launch() { return await base.action('launchApp', {}); },
      async activate() { return await base.action('activate', {}); },
      async getWindows() { return await base.call('listWindows', {}); },
      getWindow(windowId) {
        if (typeof windowId !== 'string' || windowId.length === 0) {
          return Promise.reject(new Error('getWindow params.windowId: invalid window id'));
        }
        return Promise.resolve(createCuaWindow(appHandle, windowId, capabilities));
      },
    };
  }

  return { createCuaApp };
}

)JS"
