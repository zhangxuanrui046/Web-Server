#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import cgi
import sys
import io

# Make stdout UTF-8 for Python 3.6
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8')

print("Content-Type: text/html; charset=utf-8")
print()

form = cgi.FieldStorage()
username = form.getfirst("username", "")
password = form.getfirst("password", "")

html = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
    <meta charset="utf-8">
    <title>CGI 回显测试</title>
    <style>
        body {{
            margin: 0;
            padding: 0;
            background: linear-gradient(135deg, #6a9cf8, #87e0ff);
            font-family: "Microsoft YaHei", sans-serif;
            display: flex;
            justify-content: center;
            align-items: center;
            height: 100vh;
        }}
        .container {{
            background: #ffffff;
            padding: 30px 40px;
            border-radius: 12px;
            box-shadow: 0 8px 25px rgba(0,0,0,0.15);
            width: 380px;
            text-align: center;
        }}
        h3 {{
            color: #333333;
            font-size: 22px;
            margin-bottom: 20px;
        }}
        p {{
            font-size: 16px;
            color: #555555;
            margin: 8px 0;
            word-break: break-all;
        }}
        a.button {{
            display: inline-block;
            margin-top: 20px;
            padding: 10px 20px;
            background: #4a8bff;
            color: white;
            border-radius: 6px;
            text-decoration: none;
            transition: 0.25s;
        }}
        a.button:hover {{
            background: #3b74d8;
        }}
    </style>
</head>
<body>
    <div class="container">
        <h3>Test Result Of CGI</h3>
        <p>username = {username}</p>
        <p>password = {password}</p>
        <a class="button" href="/login.html">返回登录</a>
    </div>
</body>
</html>
"""

print(html)
