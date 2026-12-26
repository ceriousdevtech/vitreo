@echo off
rem NORMALIZE: vol
vol
echo el=%errorlevel%
vol C:
echo el=%errorlevel%
vol Q:
echo el=%errorlevel%
vol C: C:
echo el=%errorlevel%
