#pragma once
template <class T> struct Mix : T { int twice() const { return this->kind() * 2; } };
template <class T> struct Is { using type = T; };
template <class T> struct Through : Is<T>::type {};
