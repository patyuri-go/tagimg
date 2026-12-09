// 前端作品任务并发池：固定并发领取任务，首个失败后不再领取新任务，
// 已经在执行的任务继续完成，最后返回收集到的错误。
export const DEFAULT_TASK_CONCURRENCY = 5;

function normalizeConcurrency(value, itemCount) {
  const numeric = Number(value);
  const requested =
    Number.isFinite(numeric) && numeric >= 1
      ? Math.floor(numeric)
      : DEFAULT_TASK_CONCURRENCY;
  return Math.max(1, Math.min(itemCount || 1, requested));
}

export async function runTaskPool(items, concurrency, worker) {
  const list = Array.isArray(items) ? items : [];
  if (list.length === 0) {
    return [];
  }

  const limit = normalizeConcurrency(concurrency, list.length);
  let nextIndex = 0;
  let stopped = false;
  const errors = [];
  const runners = [];

  const runner = async () => {
    while (!stopped) {
      const index = nextIndex;
      nextIndex += 1;
      if (index >= list.length) {
        return;
      }
      try {
        await worker(list[index], index);
      } catch (error) {
        errors.push(error);
        stopped = true;
        return;
      }
    }
  };

  for (let index = 0; index < limit; index += 1) {
    runners.push(runner());
  }

  await Promise.all(runners);
  return errors;
}