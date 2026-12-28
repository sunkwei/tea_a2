# -*- coding: utf-8 -*-
"""贪吃蛇对抗：规则内核 + 算法代码执行 + 编排。

    snake.rules    纯规则（不碰 IO、不看钟）
    snake.contract 算法契约：decide(view) 的入参/返回值、坐标与方向
    snake.worker   参赛者代码的独立子进程（stdin/stdout JSON）
    snake.arena    对局执行器：逐轮跑代码、记回放、回放
    snake.match    共享对局目录：名单 / 提交 / 笔记 / 结果 / 回放 / 战绩
    snake.bot      离线「参赛者」：不调 LLM，直接产出一份算法代码
    snake.player   拉起 N 个参赛实例 + 1 个裁判实例，逐局跑对抗
    snake.prompts  参赛者 / 裁判两条任务专属提示词

只用标准库，Python 3.6 兼容。
"""

__all__ = ["rules", "contract", "worker", "arena", "match", "bot", "player",
           "prompts"]
