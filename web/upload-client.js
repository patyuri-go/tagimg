// 前端上传客户端：只负责 GraphQL 控制面和原始二进制 PUT，不处理界面。
// 上传流程：createUploadTask -> 并发 PUT 图片 -> 轮询 READY -> submitUploadTask
// -> 轮询 SUCCEEDED / FAILED。

const GRAPHQL_ENDPOINT = "/graphql";
const DEFAULT_CONCURRENCY = 4;
const DEFAULT_POLL_INTERVAL = 500;
const SUBMIT_RETRY_BASE_MS = 200;
const SUBMIT_RETRY_MAX_MS = 4000;
const SUBMIT_RETRY_ATTEMPTS = 10;

// 所有任务查询共用同一组字段，避免各处漏字段。
const TASK_FIELDS = `
  id
  state
  imageCount
  images {
    index
    uploadUrl
  }
  result {
    artworkId
    imageIds
    scannedTagCount
  }
  error {
    code
    imageIndex
    message
  }
`;

const CREATE_UPLOAD_TASK_MUTATION = `
  mutation CreateUploadTask($input: CreateUploadTaskInput!) {
    createUploadTask(input: $input) {
      ${TASK_FIELDS}
    }
  }
`;

const UPLOAD_TASK_QUERY = `
  query UploadTask($taskId: ID!) {
    uploadTask(taskId: $taskId) {
      ${TASK_FIELDS}
    }
  }
`;

const SUBMIT_UPLOAD_TASK_MUTATION = `
  mutation SubmitUploadTask($taskId: ID!) {
    submitUploadTask(taskId: $taskId) {
      ${TASK_FIELDS}
    }
  }
`;

// HTTP 状态码到错误码的兜底映射；服务端返回 JSON 错误时不使用。
const HTTP_ERROR_CODES = {
  400: "INVALID_ARGUMENT",
  404: "TASK_NOT_FOUND",
  409: "INVALID_STATE",
  413: "IMAGE_TOO_LARGE",
  503: "QUEUE_FULL",
};

export class UploadClientError extends Error {
  constructor(message, options = {}) {
    super(message);
    this.name = "UploadClientError";
    this.code = options.code || "INTERNAL_ERROR";
    this.retryable = Boolean(options.retryable);
    this.taskId = options.taskId;
    this.imageIndex = options.imageIndex;
    this.httpStatus = options.httpStatus;
  }
}

function codeForStatus(status) {
  return HTTP_ERROR_CODES[status] || "INTERNAL_ERROR";
}

function isAbortError(error) {
  return Boolean(error && error.name === "AbortError");
}

function cancelledError(context = {}) {
  return new UploadClientError("上传已取消", {
    code: "CANCELLED",
    taskId: context.taskId,
    imageIndex: context.imageIndex,
  });
}

function throwIfAborted(signal) {
  if (signal && signal.aborted) {
    throw cancelledError();
  }
}

// 统一给错误补上任务/图片上下文，保留原始错误码。
function withContext(error, context = {}) {
  const clientError =
    error instanceof UploadClientError
      ? error
      : new UploadClientError(
          error && error.message ? error.message : "上传失败",
          {
            code: context.code || "INTERNAL_ERROR",
            retryable: Boolean(context.retryable),
          },
        );
  if (context.taskId != null && clientError.taskId == null) {
    clientError.taskId = context.taskId;
  }
  if (context.imageIndex != null && clientError.imageIndex == null) {
    clientError.imageIndex = context.imageIndex;
  }
  if (context.httpStatus != null && clientError.httpStatus == null) {
    clientError.httpStatus = context.httpStatus;
  }
  return clientError;
}

function delay(ms, signal) {
  return new Promise((resolve, reject) => {
    if (signal && signal.aborted) {
      reject(cancelledError());
      return;
    }

    let timer = 0;
    const cleanup = () => {
      clearTimeout(timer);
      if (signal) {
        signal.removeEventListener("abort", onAbort);
      }
    };
    const onAbort = () => {
      cleanup();
      reject(cancelledError());
    };

    timer = setTimeout(() => {
      cleanup();
      resolve();
    }, Math.max(0, ms));

    if (signal) {
      signal.addEventListener("abort", onAbort, { once: true });
    }
  });
}

// 发送 GraphQL 请求；只做协议层错误处理，业务状态由调用方判断。
async function postGraphQL(query, variables, options = {}) {
  const { signal } = options;

  throwIfAborted(signal);

  let response;
  try {
    response = await fetch(GRAPHQL_ENDPOINT, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ query, variables }),
      signal,
    });
  } catch (error) {
    if (isAbortError(error) || (signal && signal.aborted)) {
      throw cancelledError();
    }
    throw new UploadClientError("网络请求失败", {
      code: "NETWORK_ERROR",
      retryable: true,
    });
  }

  let payload = null;
  try {
    payload = await response.json();
  } catch {
    payload = null;
  }

  // GraphQL 即使 HTTP 非 200 也可能带回 errors，优先使用错误码。
  if (payload && Array.isArray(payload.errors) && payload.errors.length > 0) {
    const first = payload.errors[0] || {};
    const extensions = first.extensions || {};
    throw new UploadClientError(
      first.message || `请求失败（HTTP ${response.status}）`,
      {
        code: extensions.code || "INTERNAL_ERROR",
        retryable: Boolean(extensions.retryable),
        httpStatus: response.status,
      },
    );
  }

  if (!response.ok) {
    throw new UploadClientError(`请求失败（HTTP ${response.status}）`, {
      code: codeForStatus(response.status),
      httpStatus: response.status,
    });
  }

  if (!payload) {
    throw new UploadClientError("服务端返回的不是合法 JSON", {
      code: "INTERNAL_ERROR",
      httpStatus: response.status,
    });
  }

  return payload.data || {};
}

export async function createUploadTask(input, options = {}) {
  const data = await postGraphQL(
    CREATE_UPLOAD_TASK_MUTATION,
    { input },
    options,
  );
  const task = data.createUploadTask;
  if (!task || !task.id) {
    throw new UploadClientError("服务端没有返回上传任务", {
      code: "INTERNAL_ERROR",
    });
  }
  return task;
}

export async function uploadTask(taskId, options = {}) {
  const data = await postGraphQL(UPLOAD_TASK_QUERY, { taskId }, options);
  return data.uploadTask || null;
}

export async function submitUploadTask(taskId, options = {}) {
  try {
    const data = await postGraphQL(
      SUBMIT_UPLOAD_TASK_MUTATION,
      { taskId },
      options,
    );
    const task = data.submitUploadTask;
    if (!task || !task.id) {
      throw new UploadClientError("服务端没有返回上传任务", {
        code: "INTERNAL_ERROR",
      });
    }
    return task;
  } catch (error) {
    throw withContext(error, { taskId });
  }
}

function errorFromResponse(responseText, httpStatus, context = {}) {
  let payload = null;
  if (responseText) {
    try {
      payload = JSON.parse(responseText);
    } catch {
      payload = null;
    }
  }

  const body = payload && payload.error ? payload.error : null;
  const code =
    body && body.code ? body.code : codeForStatus(httpStatus);
  // 错误体缺字段时保留状态码，方便界面区分队列满、图片过大等情况。
  const message =
    body && body.message
      ? body.message
      : `图片上传失败（HTTP ${httpStatus}）`;

  return new UploadClientError(message, {
    code,
    retryable: Boolean(body && body.retryable),
    taskId: context.taskId,
    imageIndex: context.imageIndex,
    httpStatus,
  });
}

// XHR 能提供 upload.onprogress；202 视为成功且不解析响应体。
function uploadWithXhr(uploadUrl, fileOrBlob, context) {
  const { signal, onProgress, taskId, imageIndex } = context;

  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    let settled = false;
    let abortedBySignal = false;

    const removeAbortListener = () => {
      if (signal) {
        signal.removeEventListener("abort", handleAbort);
      }
    };
    const settle = (callback) => {
      if (settled) {
        return;
      }
      settled = true;
      removeAbortListener();
      callback();
    };
    const handleAbort = () => {
      abortedBySignal = true;
      xhr.abort();
    };

    xhr.open("PUT", uploadUrl, true);

    xhr.upload.onprogress = (event) => {
      if (!onProgress) {
        return;
      }
      const total = event.total || fileOrBlob.size || 0;
      onProgress(event.loaded || 0, total);
    };

    xhr.onload = () => {
      settle(() => {
        if (xhr.status === 202) {
          if (onProgress && typeof fileOrBlob.size === "number") {
            onProgress(fileOrBlob.size, fileOrBlob.size);
          }
          resolve({ taskId, imageIndex });
          return;
        }
        reject(errorFromResponse(xhr.responseText, xhr.status, context));
      });
    };

    xhr.onerror = () => {
      settle(() =>
        reject(
          new UploadClientError("图片上传失败", {
            code: "NETWORK_ERROR",
            retryable: true,
            taskId,
            imageIndex,
          }),
        ),
      );
    };

    xhr.ontimeout = () => {
      settle(() =>
        reject(
          new UploadClientError("图片上传超时", {
            code: "TIMEOUT",
            retryable: true,
            taskId,
            imageIndex,
          }),
        ),
      );
    };

    xhr.onabort = () => {
      settle(() => {
        if (abortedBySignal || (signal && signal.aborted)) {
          reject(cancelledError(context));
          return;
        }
        reject(
          new UploadClientError("图片上传已取消", {
            code: "CANCELLED",
            taskId,
            imageIndex,
          }),
        );
      });
    };

    if (signal) {
      // 先挂监听再检查，避免检查与发送之间被取消后 Promise 永挂。
      signal.addEventListener("abort", handleAbort, { once: true });
      if (signal.aborted) {
        abortedBySignal = true;
        xhr.abort();
        // 未 send 的 XHR 可能不触发 onabort，这里直接结算。
        settle(() => reject(cancelledError(context)));
        return;
      }
    }

    try {
      xhr.send(fileOrBlob);
    } catch (error) {
      settle(() =>
        reject(
          new UploadClientError(error.message || "图片上传失败", {
            code: "NETWORK_ERROR",
            retryable: true,
            taskId,
            imageIndex,
          }),
        ),
      );
    }
  });
}

// 没有 XMLHttpRequest 时退回 fetch；仍然是普通 Blob 请求体，不做流式上传。
async function uploadWithFetch(uploadUrl, fileOrBlob, context) {
  const { signal, onProgress, taskId, imageIndex } = context;

  let response;
  try {
    response = await fetch(uploadUrl, {
      method: "PUT",
      body: fileOrBlob,
      signal,
    });
  } catch (error) {
    if (isAbortError(error) || (signal && signal.aborted)) {
      throw cancelledError(context);
    }
    throw new UploadClientError("图片上传失败", {
      code: "NETWORK_ERROR",
      retryable: true,
      taskId,
      imageIndex,
    });
  }

  if (response.status === 202) {
    if (onProgress && typeof fileOrBlob.size === "number") {
      onProgress(fileOrBlob.size, fileOrBlob.size);
    }
    return { taskId, imageIndex };
  }

  let text = "";
  try {
    text = await response.text();
  } catch {
    text = "";
  }
  throw errorFromResponse(text, response.status, context);
}

export async function uploadImage(task, index, fileOrBlob, options = {}) {
  const { signal, onProgress } = options;
  const taskId = task && task.id;

  if (signal && signal.aborted) {
    throw cancelledError({ taskId, imageIndex: index });
  }
  if (!fileOrBlob) {
    throw new UploadClientError("缺少要上传的图片文件", {
      code: "INVALID_ARGUMENT",
      taskId,
      imageIndex: index,
    });
  }

  const slot = Array.isArray(task && task.images)
    ? task.images.find((item) => item.index === index)
    : null;
  if (!slot || !slot.uploadUrl) {
    throw new UploadClientError("上传任务中没有对应的图片槽位", {
      code: "INVALID_ARGUMENT",
      taskId,
      imageIndex: index,
    });
  }

  const context = {
    signal,
    onProgress,
    taskId,
    imageIndex: index,
  };

  if (typeof XMLHttpRequest === "function") {
    return uploadWithXhr(slot.uploadUrl, fileOrBlob, context);
  }
  return uploadWithFetch(slot.uploadUrl, fileOrBlob, context);
}

// 固定数量 worker 的并发池；失败后不再领取新任务。
async function runPool(items, concurrency, worker) {
  const list = Array.isArray(items) ? items : [];
  const requested = Math.floor(Number(concurrency)) || DEFAULT_CONCURRENCY;
  const limit = Math.max(1, Math.min(list.length || 1, requested));
  let next = 0;
  let failed = false;

  const runners = [];
  for (let i = 0; i < limit; i += 1) {
    runners.push(
      (async () => {
        while (true) {
          if (failed) {
            return;
          }
          const index = next;
          next += 1;
          if (index >= list.length) {
            return;
          }
          try {
            await worker(list[index], index);
          } catch (error) {
            failed = true;
            throw error;
          }
        }
      })(),
    );
  }

  await Promise.all(runners);
}

function taskFailureError(task) {
  const detail = task && task.error ? task.error : null;
  return new UploadClientError(
    (detail && detail.message) || "上传任务失败",
    {
      code: (detail && detail.code) || "INTERNAL_ERROR",
      retryable: false,
      taskId: task && task.id,
      imageIndex: detail && detail.imageIndex,
    },
  );
}

async function pollTaskUntil(taskId, options, isDone, onTask) {
  while (true) {
    throwIfAborted(options.signal);

    let task;
    try {
      task = await uploadTask(taskId, { signal: options.signal });
    } catch (error) {
      throw withContext(error, { taskId });
    }

    if (!task) {
      throw new UploadClientError("上传任务不存在", {
        code: "TASK_NOT_FOUND",
        taskId,
      });
    }

    if (typeof onTask === "function") {
      try {
        onTask(task);
      } catch {
        // 进度回调异常不影响轮询。
      }
    }

    if (task.state === "FAILED") {
      throw taskFailureError(task);
    }
    if (isDone(task)) {
      return task;
    }

    await delay(options.pollIntervalMs, options.signal);
  }
}

function waitForReady(taskId, options, onTask) {
  return pollTaskUntil(
    taskId,
    options,
    (task) => task.state === "READY" || task.state === "SUCCEEDED",
    onTask,
  );
}

function waitForResult(taskId, options, onTask) {
  return pollTaskUntil(
    taskId,
    options,
    (task) => task.state === "SUCCEEDED",
    onTask,
  );
}

// submit 只重试 NOT_READY，其它错误立即抛给调用方。
async function submitWithRetry(taskId, options) {
  let attempt = 0;
  while (true) {
    throwIfAborted(options.signal);

    try {
      return await submitUploadTask(taskId, { signal: options.signal });
    } catch (error) {
      const clientError = withContext(error, { taskId });
      if (clientError.code !== "NOT_READY") {
        throw clientError;
      }
      if (attempt >= SUBMIT_RETRY_ATTEMPTS) {
        throw clientError;
      }

      const delayMs = Math.min(
        SUBMIT_RETRY_BASE_MS * 2 ** attempt,
        SUBMIT_RETRY_MAX_MS,
      );
      attempt += 1;
      await delay(delayMs, options.signal);
    }
  }
}

// 把高层图片项转成 GraphQL 输入；未提供的可选字段交给 schema 默认值。
function toImageInput(image) {
  const input = {};
  if (Array.isArray(image.tags)) {
    input.tags = image.tags;
  }
  if (image.dimensions) {
    input.dimensions = image.dimensions;
  }
  if (image.frameCount != null) {
    input.frameCount = image.frameCount;
  }
  if (image.mimeType) {
    input.mimeType = image.mimeType;
  }
  if (image.takenAt) {
    input.takenAt = image.takenAt;
  }
  return input;
}

function createProgressReporter(options, total) {
  const onProgress = options.onProgress;

  return (phase, completed, task) => {
    if (typeof onProgress !== "function") {
      return;
    }
    const payload = { phase, completed, total };
    if (task) {
      payload.task = task;
    }
    try {
      onProgress(payload);
    } catch {
      // 进度回调异常不应中断上传。
    }
  };
}

export async function uploadArtwork(input, options = {}) {
  const {
    concurrency = DEFAULT_CONCURRENCY,
    signal,
    onImageStage,
    pollIntervalMs = DEFAULT_POLL_INTERVAL,
  } = options;

  const images = Array.isArray(input && input.images) ? input.images : [];
  const total = images.length;
  const emit = createProgressReporter(options, total);
  const emitImageStage = (index, stage, error) => {
    if (typeof onImageStage !== "function") {
      return;
    }
    try {
      onImageStage(index, stage, error);
    } catch {
      // 单图状态回调异常不应中断上传。
    }
  };
  // 非正数轮询间隔会形成忙循环，回退到默认值。
  const interval =
    Number(pollIntervalMs) > 0
      ? Number(pollIntervalMs)
      : DEFAULT_POLL_INTERVAL;
  const pollOptions = { signal, pollIntervalMs: interval };

  throwIfAborted(signal);
  emit("creating", 0);

  let task;
  try {
    task = await createUploadTask(
      {
        artwork: input.artwork,
        images: images.map(toImageInput),
      },
      { signal },
    );
  } catch (error) {
    throw withContext(error);
  }

  const taskId = task.id;

  try {
    emit("uploading", 0, task);

    let completed = 0;
    await runPool(images, concurrency, async (image, index) => {
      emitImageStage(index, "uploading");
      try {
        await uploadImage(task, index, image.file, { signal });
      } catch (error) {
        const wrapped = withContext(error, { taskId, imageIndex: index });
        emitImageStage(index, "failed", wrapped);
        throw wrapped;
      }
      emitImageStage(index, "uploaded");
      completed += 1;
      emit("uploading", completed, task);
    });

    // 所有 PUT 成功后才询问 READY，避免提前提交。
    emit("waiting-ready", total, task);
    task = await waitForReady(taskId, pollOptions, (next) => {
      emit("waiting-ready", total, next);
    });

    emit("submitting", total, task);
    task = await submitWithRetry(taskId, pollOptions);

    emit("waiting-result", total, task);
    task = await waitForResult(taskId, pollOptions, (next) => {
      emit("waiting-result", total, next);
    });

    return { task, result: task.result };
  } catch (error) {
    throw withContext(error, { taskId });
  }
}