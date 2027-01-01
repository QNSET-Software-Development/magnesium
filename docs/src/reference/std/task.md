# task

Same-VM task queue.

## task.run(fn)

Queue `fn`, a function made with `fn`, for execution on the same VM's event loop. It is not an isolated VM and not a native thread.

```magnesium
task.run(fn()
    print("deferred work")
end)
print("queued")
```

`task.run` returns `null`. Queued functions run one after another, in the order they were queued, after the whole top-level script has finished; the example prints `queued` first. A task that fails stops the remaining tasks.
